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

void H6Require(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity-h6: %s\n", message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "parity-h6 assertion failed");
	}
}

void H6CheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-h6 hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		std::fflush(stderr);
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

class H6GpuContext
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

	explicit H6GpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		H6Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		H6CheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		H6CheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		H6CheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		H6CheckHr(list->Close(), "close initial command list");
		H6CheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		H6Require(fenceEvent != nullptr, "create fence event");
	}

	~H6GpuContext()
	{
		if (std::uncaught_exceptions() > 0)
			DumpDebugMessages();
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		H6CheckHr(allocator->Reset(), "reset allocator");
		H6CheckHr(list->Reset(allocator.Get(), nullptr), "reset command list");
	}

	void WaitIdle()
	{
		++fenceValue;
		H6CheckHr(queue->Signal(fence.Get(), fenceValue), "signal fence idle");
		if (fence->GetCompletedValue() < fenceValue) {
			H6CheckHr(fence->SetEventOnCompletion(fenceValue, fenceEvent), "set fence idle event");
			H6Require(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait for fence idle");
		}
	}

	void ExecuteAndWait()
	{
		H6CheckHr(list->Close(), "close command list");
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

ComPtr<ID3D12Resource> CreateH6UploadBuffer(ID3D12Device *dev, UINT64 size, const void *data = nullptr)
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
	H6CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)), "create upload buffer");
	if (data) {
		void *mapped = nullptr;
		H6CheckHr(buf->Map(0, nullptr, &mapped), "map upload buffer");
		std::memcpy(mapped, data, static_cast<size_t>(size));
		buf->Unmap(0, nullptr);
	}
	return buf;
}

ComPtr<ID3D12Resource> CreateH6DefaultBuffer(ID3D12Device *dev, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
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
	H6CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&buf)),
		"create default buffer");
	return buf;
}

ComPtr<ID3D12Resource> CreateH6ReadbackBuffer(ID3D12Device *dev, UINT64 size)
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
	H6CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)), "create readback buffer");
	return buf;
}

ComPtr<ID3D12Resource> CreateH6Texture2D(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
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
	H6CheckHr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&tex)),
		"create texture2d");
	return tex;
}

std::vector<uint8_t> ReadbackH6BufferBytes(H6GpuContext &ctx, ID3D12Resource *src, UINT64 bytes,
	D3D12_RESOURCE_STATES beforeState)
{
	ComPtr<ID3D12Resource> rb = CreateH6ReadbackBuffer(ctx.wrappedDevice.Get(), bytes);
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
	ctx.list->CopyBufferRegion(rb.Get(), 0, src, 0, bytes);
	if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = beforeState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();
	std::vector<uint8_t> out(static_cast<size_t>(bytes));
	void *mapped = nullptr;
	D3D12_RANGE range{ 0, static_cast<SIZE_T>(bytes) };
	H6CheckHr(rb->Map(0, &range, &mapped), "map readback");
	std::memcpy(out.data(), mapped, static_cast<size_t>(bytes));
	D3D12_RANGE empty{ 0, 0 };
	rb->Unmap(0, &empty);
	return out;
}

std::array<uint8_t, 4> ReadbackH6PixelRgba8(H6GpuContext &ctx, ID3D12Resource *tex,
	D3D12_RESOURCE_STATES beforeState)
{
	ComPtr<ID3D12Resource> rb = CreateH6ReadbackBuffer(ctx.wrappedDevice.Get(), 256);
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
	H6CheckHr(rb->Map(0, &range, &mapped), "map pixel readback");
	std::memcpy(px.data(), mapped, 4);
	D3D12_RANGE empty{ 0, 0 };
	rb->Unmap(0, &empty);
	return px;
}

ComPtr<ID3DBlob> CompileH6Shader(const char *src, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> blob, err;
	const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &err);
	if (FAILED(hr)) {
		if (err)
			std::fprintf(stderr, "CompileH6Shader failed: %.*s\n",
				static_cast<int>(err->GetBufferSize()), static_cast<const char *>(err->GetBufferPointer()));
		H6CheckHr(hr, "D3DCompile");
	}
	return blob;
}

std::string HexHashH6A(uint64_t hash)
{
	std::ostringstream oss;
	oss << std::hex << std::setfill('0') << std::setw(16) << hash;
	return oss.str();
}

void WriteUtf8TextFile(const std::filesystem::path &path, const std::string &utf8)
{
	std::filesystem::create_directories(path.parent_path());
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	H6Require(f.good(), "open utf8 file");
	f.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
	H6Require(f.good(), "write utf8 file");
}

struct H6LockWarningSink
{
	inline static std::string lastMessage;
	inline static int count = 0;

	static void OnWarning(const char *msg)
	{
		++count;
		lastMessage = msg ? msg : "";
	}
};

struct H6VertexPos
{
	float x, y, z, w;
};

void TestH6aCoreVmLockParity(IDXGIFactory4 *, ID3D12Device *device)
{
	H6GpuContext ctx(device);
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h6a_parity_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// 1. [Logging] debug_locks production SRWLOCK IAT hooking
	{
		DX12LockOrderChecker::Reset();
		H6LockWarningSink::lastMessage.clear();
		H6LockWarningSink::count = 0;
		DX12LockOrderChecker::SetWarningCallback(&H6LockWarningSink::OnWarning);

		const auto iniPath = dir / "lock_on.ini";
		WriteUtf8TextFile(iniPath, "[Logging]\ndebug_locks = 1\n");
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6a load debug_locks=1 INI");
		H6Require(DX12LockOrderChecker::IsEnabled(), "H6a debug_locks enabled");
		H6Require(DX12LockOrderChecker::SelfModuleHooksInstalled(), "H6a self-module SRWLOCK IAT hooks installed");

		SRWLOCK lockA = SRWLOCK_INIT;
		SRWLOCK lockB = SRWLOCK_INIT;

		// Recursive shared acquire on lockA must not leak stack entries or false-positive.
		AcquireSRWLockShared(&lockA);
		AcquireSRWLockShared(&lockA);
		ReleaseSRWLockShared(&lockA);
		ReleaseSRWLockShared(&lockA);
		H6Require(DX12LockOrderChecker::CycleCount() == 0, "H6a recursive shared acquire has zero false positives");

		// Establish A -> B order via real production DX12_LOCK_ACQUIRE macros.
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&lockA, "H6a.LockA");
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&lockB, "H6a.LockB");
		ReleaseSRWLockExclusive(&lockB);
		ReleaseSRWLockExclusive(&lockA);
		H6Require(DX12LockOrderChecker::CycleCount() == 0, "H6a A->B establishes edge without cycle");

		// Invert B -> A via plain AcquireSRWLockExclusive / DX12_LOCK_ACQUIRE_SHARED.
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&lockB, "H6a.LockB");
		DX12_LOCK_ACQUIRE_SHARED(&lockA, "H6a.LockA");
		ReleaseSRWLockShared(&lockA);
		ReleaseSRWLockExclusive(&lockB);
		H6Require(DX12LockOrderChecker::CycleCount() >= 1, "H6a B->A inversion detected through production SRWLOCK IAT hook");
		H6Require(H6LockWarningSink::count >= 1, "H6a warning callback fired on inversion");
		H6Require(H6LockWarningSink::lastMessage.find("H6a.LockA") != std::string::npos &&
			H6LockWarningSink::lastMessage.find("H6a.LockB") != std::string::npos,
			"H6a lock inversion message includes hinted lock names");

		// Disable via reload and verify no further cycle increments.
		const uint64_t beforeOff = DX12LockOrderChecker::CycleCount();
		const auto iniOff = dir / "lock_off.ini";
		WriteUtf8TextFile(iniOff, "[Logging]\ndebug_locks = 0\n");
		H6Require(DX12ModRuntimeLoad(iniOff.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6a load debug_locks=0 INI");
		H6Require(!DX12LockOrderChecker::IsEnabled(), "H6a debug_locks disabled after reload");
		AcquireSRWLockExclusive(&lockB);
		AcquireSRWLockExclusive(&lockA);
		ReleaseSRWLockExclusive(&lockA);
		ReleaseSRWLockExclusive(&lockB);
		H6Require(DX12LockOrderChecker::CycleCount() == beforeOff, "H6a disabled debug_locks does not report cycles");
		DX12LockOrderChecker::SetWarningCallback(nullptr);
		DX12LockOrderChecker::Reset();
	}

	// 2. Bounded recursion (CPU/Present + Draw), PoolA = null (ResetPool(false)),
	//    hyphenated/Unicode expression tokens, BindHazards 3 fixes, and frame-var prescan
	ComPtr<ID3DBlob> vsBlob = CompileH6Shader(
		"struct VSIn { float4 pos : POSITION; };\n"
		"float4 main(VSIn v) : SV_POSITION { return v.pos; }\n",
		"main", "vs_5_0");
	ComPtr<ID3DBlob> psRawBlob = CompileH6Shader(
		"ByteAddressBuffer rawBuf : register(t0);\n"
		"float4 main() : SV_TARGET {\n"
		"  uint v = rawBuf.Load(0);\n"
		"  return float4((v & 0xFF) / 255.0, ((v >> 8) & 0xFF) / 255.0, ((v >> 16) & 0xFF) / 255.0, 1.0);\n"
		"}\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> psSolidBlob = CompileH6Shader(
		"float4 main() : SV_TARGET { return float4(0.0, 1.0, 0.0, 1.0); }\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> csIndBlob = CompileH6Shader(
		"RWByteAddressBuffer outBuf : register(u0);\n"
		"[numthreads(1,1,1)] void main() { outBuf.Store(0, 0x13572468u); }\n",
		"main", "cs_5_0");

	const uint64_t psRawHash = DX12ModHashShaderBytecode(psRawBlob->GetBufferPointer(), psRawBlob->GetBufferSize());
	const uint64_t psSolidHash = DX12ModHashShaderBytecode(psSolidBlob->GetBufferPointer(), psSolidBlob->GetBufferSize());
	const uint64_t csIndHash = DX12ModHashShaderBytecode(csIndBlob->GetBufferPointer(), csIndBlob->GetBufferSize());

	// Root signature for psRaw: 1 SRV table t0..t1
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 2;
	srvRange.BaseShaderRegister = 0;
	srvRange.OffsetInDescriptorsFromTableStart = 0;
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.DescriptorTable.NumDescriptorRanges = 1;
	gfxParam.DescriptorTable.pDescriptorRanges = &srvRange;
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{};
	gfxRsDesc.NumParameters = 1;
	gfxRsDesc.pParameters = &gfxParam;
	gfxRsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H6CheckHr(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize gfx rs");
	ComPtr<ID3D12RootSignature> gfxRs;
	H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "create gfx rs");

	D3D12_INPUT_ELEMENT_DESC inputElem{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = gfxRs.Get();
	psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
	psoDesc.PS = { psRawBlob->GetBufferPointer(), psRawBlob->GetBufferSize() };
	psoDesc.InputLayout = { &inputElem, 1 };
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.SampleDesc.Count = 1;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	ComPtr<ID3D12PipelineState> psoRaw;
	H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoRaw)), "create psoRaw");

	psoDesc.PS = { psSolidBlob->GetBufferPointer(), psSolidBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoSolid;
	H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoSolid)), "create psoSolid");

	// Compute root signature + PSO for DispatchIndirect
	D3D12_DESCRIPTOR_RANGE uavRange{};
	uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	uavRange.NumDescriptors = 1;
	uavRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER csParam{};
	csParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParam.DescriptorTable.NumDescriptorRanges = 1;
	csParam.DescriptorTable.pDescriptorRanges = &uavRange;
	csParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC csRsDesc{};
	csRsDesc.NumParameters = 1;
	csRsDesc.pParameters = &csParam;
	ComPtr<ID3DBlob> csRsBlob;
	H6CheckHr(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &rsErr), "serialize cs rs");
	ComPtr<ID3D12RootSignature> csRs;
	H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(),
		IID_PPV_ARGS(&csRs)), "create cs rs");
	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRs.Get();
	csPsoDesc.CS = { csIndBlob->GetBufferPointer(), csIndBlob->GetBufferSize() };
	ComPtr<ID3D12PipelineState> psoCsInd;
	H6CheckHr(ctx.wrappedDevice->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&psoCsInd)), "create psoCsInd");

	// Fullscreen triangle VB + StreamOut buffer + Raw buffer
	const H6VertexPos tri[3] = {
		{ -1.0f, -1.0f, 0.0f, 1.0f },
		{ -1.0f,  3.0f, 0.0f, 1.0f },
		{  3.0f, -1.0f, 0.0f, 1.0f },
	};
	ComPtr<ID3D12Resource> vbTri = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), sizeof(tri), tri);

	// 4 bytes = RGBA(0x20, 0xA0, 0xE0, 0xFF) packed into uint32 = 0xFFE0A020
	const uint32_t rawWord[4] = { 0xFFE0A020u, 0, 0, 0 };
	const auto rawBinPath = dir / "raw_buf.bin";
	{
		std::ofstream bf(rawBinPath, std::ios::binary | std::ios::trunc);
		bf.write(reinterpret_cast<const char *>(rawWord), sizeof(rawWord));
	}

	// Write minimal custom shader HLSLs for native [Present] r_bb / f_bb check
	const auto presentHlsl = dir / "present_bb.hlsl";
	WriteUtf8TextFile(presentHlsl,
		"Texture2D<float4> tex : register(t0);\n"
		"float4 main(uint id : SV_VertexID) : SV_POSITION { return float4(0,0,0,1); }\n");
	const auto presentPsHlsl = dir / "present_bb_ps.hlsl";
	WriteUtf8TextFile(presentPsHlsl,
		"Texture2D<float4> tex : register(t0);\n"
		"float4 main() : SV_Target0 { return float4(1,1,1,1); }\n");

	// Write a namespaced child INI for BindHazards namespaced test
	const auto nsIni = dir / "ns_hazard.ini";
	WriteUtf8TextFile(nsIni,
		"namespace = hazns\n"
		"[ResourceC]\n"
		"type = Texture2D\n"
		"width = 4\n"
		"height = 4\n"
		"format = R8G8B8A8_UNORM\n"
		"[CommandListNsHaz]\n"
		"o0 = ResourceC\n"
		"ps-t0 = ResourceC\n");

	// Main INI testing:
	// - Recursion in [Constants] (CPU VM) & in Draw ([ShaderOverrideDrawRec]) & infinite-guard
	// - PoolKeep = null (ResetPool(false)) preserving slot variables & resources
	// - Hyphenated & Unicode identifiers in expressions
	// - ps-t0 = raw ResourceRawBuf
	// - DispatchIndirect draw = from_caller
	// - Compiled plan drawauto via [CommandListCompiledDrawAuto]
	// - BindHazards: post-branch no false positive, vb0 unless_null no false positive, namespaced hazard detected
	const auto mainIni = dir / "main_h6a.ini";
	{
		std::ostringstream ini;
		ini << "[Include]\n"
			<< "include = ns_hazard.ini\n"
			<< "[Constants]\n"
			<< "global $cpu_n = 5\n"
			<< "global $cpu_sum = 0\n"
			<< "global $cpu_inf = 0\n"
			<< "global $draw_n = 0\n"
			<< "global $draw_sum = 0\n"
			<< "global $draw_inf = 0\n"
			<< "global $ind_pre = 0\n"
			<< "global $ind_post = 0\n"
			<< "global $keep_var_after_reset = 0\n"
			<< "global $keep_idx_before = 0\n"
			<< "global $keep_idx_after = 0\n"
			<< "global $keep_var_after_star = 0\n"
			<< "global $hy_id = 0\n"
			<< "global $hy_size = 0\n"
			<< "global $hy_sub = 0\n"
			<< "global $hy_flt_fmt = 0\n"
			<< "global $hy_flt_id = 0\n"
			<< "global $hy_pool_sz = 0\n"
			<< "global $hy_uni_sz = 0\n"
			<< "global $flag = 1\n"
			<< "run = CommandListCpuRec\n"
			<< "run = CommandListCpuInf\n"
			<< "[CommandListCpuRec]\n"
			<< "$cpu_sum = $cpu_sum + $cpu_n\n"
			<< "$cpu_n = $cpu_n - 1\n"
			<< "if $cpu_n > 0\n"
			<< "  run = CommandListCpuRec\n"
			<< "endif\n"
			<< "[CommandListCpuInf]\n"
			<< "$cpu_inf = $cpu_inf + 1\n"
			<< "run = CommandListCpuInf\n"
			<< "[CommandListDrawRec]\n"
			<< "$draw_sum = $draw_sum + $draw_n\n"
			<< "$draw_n = $draw_n - 1\n"
			<< "if $draw_n > 0\n"
			<< "  run = CommandListDrawRec\n"
			<< "endif\n"
			<< "[CommandListDrawInf]\n"
			<< "$draw_inf = $draw_inf + 1\n"
			<< "run = CommandListDrawInf\n"
			<< "[ResourceRawBuf]\n"
			<< "type = ByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "filename = raw_buf.bin\n"
			<< "[Resource-My-Buf]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "format = R32_UINT\n"
			<< "filename = raw_buf.bin\n"
			<< "[Resource\xE4\xB8\xAD\xE6\x96\x87" "Buf]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "format = R32_UINT\n"
			<< "filename = raw_buf.bin\n"
			<< "[Filter-My-Skin]\n"
			<< "match_format = DXGI_FORMAT_R8G8B8A8_UNORM\n"
			<< "[Pool-My-Pool]\n"
			<< "pool_size = 2\n"
			<< "[PoolKeep]\n"
			<< "pool_size = 4\n"
			<< "pool_index_type = fifo\n"
			<< "[PoolKeepRing]\n"
			<< "pool_size = 4\n"
			<< "pool_index_type = ring\n"
			<< "[ResourceHazA]\n"
			<< "type = Texture2D\n"
			<< "width = 4\n"
			<< "height = 4\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "[ResourceHazB]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "byte_width = 64\n"
			<< "[CommandListPostBranchNoHazard]\n"
			<< "if $flag\n"
			<< "  post o0 = ResourceHazA\n"
			<< "else\n"
			<< "  post ps-t0 = ResourceHazA\n"
			<< "endif\n"
			<< "[CommandListIaUnlessNullNoHazard]\n"
			<< "o0 = ResourceHazB\n"
			<< "vb0 = unless_null ResourceHazB\n"
			<< "[CommandListCompiledDrawAuto]\n"
			<< "drawauto\n"
			<< "[ShaderOverrideRawAndRec]\n"
			<< "hash = " << HexHashH6A(psRawHash) << "\n"
			<< "$draw_n = 6\n"
			<< "run = CommandListDrawRec\n"
			<< "run = CommandListDrawInf\n"
			<< "$PoolKeep[100] = 77.0\n"
			<< "$PoolKeepRing[0] = 88.0\n"
			<< "$keep_idx_before = PoolKeep[100]->Index\n"
			<< "PoolKeep = null\n"
			<< "PoolKeepRing = null\n"
			<< "$keep_idx_after = PoolKeep[100]->Index\n"
			<< "$keep_var_after_reset = $PoolKeepRing[0]\n"
			<< "$PoolKeepRing[*] = null\n"
			<< "$keep_var_after_star = $PoolKeepRing[0]\n"
			<< "$hy_id = @Resource-My-Buf\n"
			<< "$hy_size = Resource-My-Buf->Size\n"
			<< "$hy_sub = Resource-My-Buf->Size - 4\n"
			<< "$hy_flt_fmt = Filter-My-Skin->Format\n"
			<< "$hy_flt_id = @Filter-My-Skin\n"
			<< "$hy_pool_sz = #Pool-My-Pool\n"
			<< "$hy_uni_sz = Resource\xE4\xB8\xAD\xE6\x96\x87" "Buf->Size\n"
			<< "ps-t0 = raw ResourceRawBuf\n"
			<< "[ShaderOverrideCompiledDrawAuto]\n"
			<< "hash = " << HexHashH6A(psSolidHash) << "\n"
			<< "run = CommandListCompiledDrawAuto\n"
			<< "handling = skip\n"
			<< "[ShaderOverrideIndCs]\n"
			<< "hash = " << HexHashH6A(csIndHash) << "\n"
			<< "pre $ind_pre = 1\n"
			<< "draw = from_caller\n"
			<< "post $ind_post = 1\n"
			<< "handling = skip\n";
		WriteUtf8TextFile(mainIni, ini.str());
	}

	// 1b. Verify static BindHazards 3 fixes independently:
	//   (a) post-phase if/else branches must NOT false-positive
	//   (b) vb0 = unless_null must NOT false-positive (preserveIaOnNull)
	//   (c) namespaced resource (\hazns\ResourceC) MUST detect bind hazard
	{
		bool w = false, e = false;
		const auto postBranchIni = dir / "haz_post_branch.ini";
		WriteUtf8TextFile(postBranchIni,
			"[Constants]\nglobal $flag = 1\n"
			"[ResourceHazA]\ntype = Texture2D\nwidth = 4\nheight = 4\nformat = R8G8B8A8_UNORM\n"
			"[CommandListPostBranchNoHazard]\n"
			"if $flag\n  post o0 = ResourceHazA\nelse\n  post ps-t0 = ResourceHazA\nendif\n");
		H6Require(DX12ModRuntimeLoad(postBranchIni.c_str(), nullptr, &w, &e, DX12ModLoadReason::UserReload),
			"H6a load post-branch BindHazards INI");
		H6Require(!w && !e, "H6a BindHazards does not false-positive across post if/else branches");

		const auto iaUnlessIni = dir / "haz_ia_unless.ini";
		WriteUtf8TextFile(iaUnlessIni,
			"[ResourceHazB]\ntype = Buffer\nstride = 4\nbyte_width = 64\n"
			"[CommandListIaUnlessNullNoHazard]\n"
			"o0 = ResourceHazB\nvb0 = unless_null ResourceHazB\n");
		H6Require(DX12ModRuntimeLoad(iaUnlessIni.c_str(), nullptr, &w, &e, DX12ModLoadReason::UserReload),
			"H6a load vb0 unless_null BindHazards INI");
		H6Require(!w && !e, "H6a BindHazards does not false-positive on vb0 = unless_null");

		const auto nsHazIni = dir / "haz_ns_main.ini";
		WriteUtf8TextFile(nsHazIni,
			"[Include]\ninclude = ns_hazard.ini\n"
			"[CommandListCallNsHaz]\n"
			"o0 = \\hazns\\ResourceC\n"
			"ps-t0 = \\hazns\\ResourceC\n");
		H6Require(DX12ModRuntimeLoad(nsHazIni.c_str(), nullptr, &w, &e, DX12ModLoadReason::UserReload),
			"H6a load namespaced BindHazards INI");
		H6Require(w && !e, "H6a BindHazards detects namespaced resource conflict (\\hazns\\ResourceC)");
	}

	bool hasWarn = false, hasErr = false;
	std::wstring status;
	H6Require(DX12ModRuntimeLoad(mainIni.c_str(), &status, &hasWarn, &hasErr, DX12ModLoadReason::UserReload),
		"H6a load main INI");
	DX12ModRefreshRuntimeStateAfterReload();
	H6Require(!hasErr, "H6a main INI loaded without errors");

	// Verify CPU VM recursion in [Constants]
	auto readVar = [](const wchar_t *name) {
		MigotoCommandVmUtils::State vm;
		return vm.Evaluate(name);
	};
	H6Require(readVar(L"$cpu_sum") == 15.0, "H6a CPU CommandList countdown recursion 5+4+3+2+1 == 15");
	H6Require(readVar(L"$cpu_inf") > 1.0 && readVar(L"$cpu_inf") <= 257.0,
		"H6a CPU CommandList infinite recursion bounded at 256");

	// Execute real WARP GPU draw with psRaw (tests draw recursion, Pool=null, hyphen/UTF tokens, ps-t0 = raw)
	ComPtr<ID3D12Resource> rt = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create rtv heap");
	ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create srv heap");
	// Bind a dummy 0-filled raw SRV at t0 so game root signature & table are valid before mod replaces it
	const uint32_t zeroWords[4] = { 0, 0, 0, 0 };
	ComPtr<ID3D12Resource> dummyBuf = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), sizeof(zeroWords), zeroWords);
	D3D12_SHADER_RESOURCE_VIEW_DESC dummySrv{};
	dummySrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	dummySrv.Format = DXGI_FORMAT_R32_TYPELESS;
	dummySrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	dummySrv.Buffer.FirstElement = 0;
	dummySrv.Buffer.NumElements = 4;
	dummySrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	ctx.wrappedDevice->CreateShaderResourceView(dummyBuf.Get(), &dummySrv, srvHeap->GetCPUDescriptorHandleForHeapStart());

	ctx.Reset();
	const float clearZero[4] = { 0, 0, 0, 0 };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	ctx.list->ClearRenderTargetView(rtv, clearZero, 0, nullptr);
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoRaw.Get());
	D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
	D3D12_RECT sc{ 0, 0, 4, 4 };
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	D3D12_VERTEX_BUFFER_VIEW vbv{ vbTri->GetGPUVirtualAddress(), sizeof(tri), sizeof(H6VertexPos) };
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	// Verify draw-time recursion, PoolKeep=null, hyphenated/Unicode expressions, and raw SRV pixel!
	H6Require(readVar(L"$draw_sum") == 21.0, "H6a Draw CommandList countdown recursion 6+5+4+3+2+1 == 21");
	H6Require(readVar(L"$draw_inf") > 1.0 && readVar(L"$draw_inf") <= 257.0,
		"H6a Draw CommandList infinite recursion bounded at 256");
	H6Require(readVar(L"$keep_idx_before") == 0.0, "H6a PoolKeep[100] mapped to slot 0 before reset");
	H6Require(readVar(L"$keep_idx_after") == -1.0, "H6a PoolKeep = null cleared FIFO index mapping for key 100");
	H6Require(readVar(L"$keep_var_after_reset") == 88.0,
		"H6a PoolKeepRing = null (ResetPool(false)) preserves slot variable 88.0");
	H6Require(readVar(L"$keep_var_after_star") == 0.0,
		"H6a $PoolKeepRing[*] = null clears slot variables");
	H6Require(readVar(L"$hy_id") != 0.0, "H6a @Resource-My-Buf tokenizes and resolves non-zero identity");
	H6Require(readVar(L"$hy_size") == 16.0, "H6a Resource-My-Buf->Size == 16");
	H6Require(readVar(L"$hy_sub") == 12.0, "H6a Resource-My-Buf->Size - 4 == 12");
	H6Require(readVar(L"$hy_flt_fmt") == static_cast<double>(DXGI_FORMAT_R8G8B8A8_UNORM),
		"H6a Filter-My-Skin->Format resolves DXGI_FORMAT_R8G8B8A8_UNORM");
	H6Require(readVar(L"$hy_flt_id") != 0.0, "H6a @Filter-My-Skin resolves non-zero identity");
	H6Require(readVar(L"$hy_pool_sz") == 2.0, "H6a #Pool-My-Pool == 2");
	H6Require(readVar(L"$hy_uni_sz") == 16.0, "H6a Unicode Resource name resolves Size == 16");

	const auto rawPx = ReadbackH6PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
	H6Require(rawPx[0] == 0x20 && rawPx[1] == 0xA0 && rawPx[2] == 0xE0 && rawPx[3] == 0xFF,
		"H6a ps-t0 = raw ResourceRawBuf rendered expected raw buffer bytes (not shadowed by useLayoutDirectSrv)");

	// 3. Verify compiled plan DrawAutoStreamOut executes real GPU drawauto!
	// Record StreamOutput counter = sizeof(tri) so DrawAuto draws 3 vertices of green!
	ComPtr<ID3D12Resource> soFilled = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), 64,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	const uint64_t filledBytes = sizeof(tri);
	ComPtr<ID3D12Resource> soFilledUp = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), 64, &filledBytes);
	ComPtr<ID3D12Resource> soVb = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), sizeof(tri),
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ctx.Reset();
	ctx.list->CopyBufferRegion(soFilled.Get(), 0, soFilledUp.Get(), 0, 8);
	ctx.list->CopyBufferRegion(soVb.Get(), 0, vbTri.Get(), 0, sizeof(tri));
	D3D12_RESOURCE_BARRIER soBars[2]{};
	soBars[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	soBars[0].Transition = { soFilled.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT };
	soBars[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	soBars[1].Transition = { soVb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER };
	ctx.list->ResourceBarrier(2, soBars);
	D3D12_STREAM_OUTPUT_BUFFER_VIEW soView{ soVb->GetGPUVirtualAddress(), sizeof(tri), soFilled->GetGPUVirtualAddress() };
	ctx.list->SOSetTargets(0, 1, &soView);
	ctx.list->SOSetTargets(0, 0, nullptr);
	ctx.list->ClearRenderTargetView(rtv, clearZero, 0, nullptr);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoSolid.Get());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	D3D12_VERTEX_BUFFER_VIEW soVbv{ soVb->GetGPUVirtualAddress(), sizeof(tri), sizeof(H6VertexPos) };
	ctx.list->IASetVertexBuffers(0, 1, &soVbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	const auto drawAutoPx = ReadbackH6PixelRgba8(ctx, rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
	H6Require(drawAutoPx[0] == 0x00 && drawAutoPx[1] == 0xFF && drawAutoPx[2] == 0x00 && drawAutoPx[3] == 0xFF,
		"H6a compiled CommandList drawauto executed real GPU stream-out draw");

	// 4. Verify draw = from_caller inside DispatchIndirect ShaderOverride
	ComPtr<ID3D12Resource> csOut = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), 64,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const D3D12_DISPATCH_ARGUMENTS dispatchArgs{ 1, 1, 1 };
	ComPtr<ID3D12Resource> indArgsBuf = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), sizeof(dispatchArgs), &dispatchArgs);
	D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
	argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	D3D12_COMMAND_SIGNATURE_DESC cmdSigDesc{};
	cmdSigDesc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
	cmdSigDesc.NumArgumentDescs = 1;
	cmdSigDesc.pArgumentDescs = &argDesc;
	ComPtr<ID3D12CommandSignature> cmdSig;
	H6CheckHr(ctx.wrappedDevice->CreateCommandSignature(&cmdSigDesc, nullptr, IID_PPV_ARGS(&cmdSig)), "create dispatch cmdsig");

	D3D12_DESCRIPTOR_HEAP_DESC csHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> csHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&csHeapDesc, IID_PPV_ARGS(&csHeap)), "create cs heap");
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.NumElements = 16;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ctx.wrappedDevice->CreateUnorderedAccessView(csOut.Get(), nullptr, &uavDesc, csHeap->GetCPUDescriptorHandleForHeapStart());

	ctx.Reset();
	ID3D12DescriptorHeap *csHeaps[] = { csHeap.Get() };
	ctx.list->SetDescriptorHeaps(1, csHeaps);
	ctx.list->SetComputeRootSignature(csRs.Get());
	ctx.list->SetComputeRootDescriptorTable(0, csHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoCsInd.Get());
	ctx.list->ExecuteIndirect(cmdSig.Get(), 1, indArgsBuf.Get(), 0, nullptr, 0);
	ctx.ExecuteAndWait();

	const auto csBytes = ReadbackH6BufferBytes(ctx, csOut.Get(), 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	uint32_t csWord = 0;
	std::memcpy(&csWord, csBytes.data(), sizeof(csWord));
	H6Require(csWord == 0x13572468u, "H6a DispatchIndirect draw = from_caller executed indirect compute dispatch");
	H6Require(readVar(L"$ind_pre") == 1.0 && readVar(L"$ind_post") == 1.0,
		"H6a DispatchIndirect pre/post ran around draw = from_caller");

	// 5. Native [Present] accepts ps-t0 = r_bb/f_bb/bb and o0 = r_bb/f_bb
	{
		const auto presIni = dir / "present_bb.ini";
		WriteUtf8TextFile(presIni,
			"[Constants]\n"
			"global $pres_bb_ran = 0\n"
			"[Present]\n"
			"$pres_bb_ran = 1\n"
			"run = CustomShaderPresBb\n"
			"[CustomShaderPresBb]\n"
			"vs = present_bb.hlsl\n"
			"ps = present_bb_ps.hlsl\n"
			"ps-t0 = r_bb\n"
			"o0 = r_bb\n"
			"draw = 3, 0\n"
			"ps-t0 = f_bb\n"
			"o0 = f_bb\n"
			"draw = 3, 0\n");
		H6Require(DX12ModRuntimeLoad(presIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6a load native Present r_bb/f_bb INI");
		DX12PresentCall presCall;
		DX12ModRunPresentPhase(nullptr, presCall, false);
		H6Require(readVar(L"$pres_bb_ran") == 1.0,
			"H6a native [Present] executes ps-t0=r_bb/f_bb and o0=r_bb/f_bb without falling back to draw path");
		H6Require((presCall.renderTargetMask & 1u) != 0 &&
			presCall.renderTargets[0] == L"__dx12_fake_bb__",
			"H6a native [Present] o0 = f_bb targets fake backbuffer");
	}

	// 6. Cold-start frameVariableReferenced prescan (non-Constants/non-Present vs frame_analysis-only control)
	{
		const auto ctrlIni = dir / "framevar_ctrl.ini";
		WriteUtf8TextFile(ctrlIni,
			"[ShaderOverrideCtrl]\n"
			"hash = 1111222233334444\n"
			"if frame_analysis\n"
			"  handling = skip\n"
			"endif\n");
		H6Require(DX12ModRuntimeLoad(ctrlIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6a load frame_analysis-only control INI");
		H6Require(!MigotoCommandVmUtils::VariableStore::frameVariableReferenced.load(std::memory_order_acquire),
			"H6a reading frame_analysis alone does not arm frame-variable polling");

		const auto fvIni = dir / "framevar_draw.ini";
		WriteUtf8TextFile(fvIni,
			"[ShaderOverrideDrawRes]\n"
			"hash = 1111222233334444\n"
			"if res_width > 0 && window_height > 0\n"
			"  handling = skip\n"
			"endif\n");
		H6Require(DX12ModRuntimeLoad(fvIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6a load draw-only res_width INI");
		H6Require(MigotoCommandVmUtils::VariableStore::frameVariableReferenced.load(std::memory_order_acquire),
			"H6a res_width/window_height in ShaderOverride arms frameVariableReferenced at load time");
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6a zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6a Core VM, Recursion, Pool, Raw SRV, DrawAuto, DispatchIndirect & Lock-Order Parity");
}

// ============================================================================
// H6b: Output/SO Bindings, Store Readback, Local CBV/UAV Properties, [Clear*],
//      Draw-triggered RunCustomCompute, Copy Options, [Constants] Properties,
//      [Key*] GPU Execution & Native [Present] GPU Execution Parity
// ============================================================================
void TestH6bContextsOutputsStoreParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	H6GpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12_parity_h6b_" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// Compile VS + 4 distinct PSs (so each draw triggers its own ShaderOverride) + SO VS + CS
	ComPtr<ID3DBlob> vsBlob = CompileH6Shader(
		"struct VSIn { float4 pos : POSITION; };\n"
		"float4 main(VSIn i) : SV_POSITION { return i.pos; }\n",
		"main", "vs_5_0");
	ComPtr<ID3DBlob> vsSoBlob = CompileH6Shader(
		"struct VSIn { float4 pos : POSITION; };\n"
		"struct VSOut { float4 pos : SV_POSITION; };\n"
		"VSOut main(VSIn i) { VSOut o; o.pos = i.pos; return o; }\n",
		"main", "vs_5_0");
	ComPtr<ID3DBlob> psPipeRt = CompileH6Shader(
		"float4 main() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> psPipeO1 = CompileH6Shader(
		"float4 main() : SV_Target0 { return float4(0.0, 0.0, 1.0, 1.0); }\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> psPipeDepth = CompileH6Shader(
		"float4 main() : SV_Target0 { return float4(1.0, 0.0, 0.0, 1.0); }\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> psStoreAndProps = CompileH6Shader(
		"float4 main() : SV_Target0 { return float4(0.5, 0.5, 0.5, 1.0); }\n",
		"main", "ps_5_0");
	ComPtr<ID3DBlob> psCsChild = CompileH6Shader(
		"float4 main() : SV_Target0 { return float4(1.0, 1.0, 0.0, 1.0); }\n",
		"main", "ps_5_0");

	const uint64_t psPipeRtHash = DX12ModHashShaderBytecode(psPipeRt->GetBufferPointer(), psPipeRt->GetBufferSize());
	const uint64_t psPipeO1Hash = DX12ModHashShaderBytecode(psPipeO1->GetBufferPointer(), psPipeO1->GetBufferSize());
	const uint64_t psPipeDepthHash = DX12ModHashShaderBytecode(psPipeDepth->GetBufferPointer(), psPipeDepth->GetBufferSize());
	const uint64_t psStoreHash = DX12ModHashShaderBytecode(psStoreAndProps->GetBufferPointer(), psStoreAndProps->GetBufferSize());
	const uint64_t psCsChildHash = DX12ModHashShaderBytecode(psCsChild->GetBufferPointer(), psCsChild->GetBufferSize());
	const uint64_t vsSoHash = DX12ModHashShaderBytecode(vsSoBlob->GetBufferPointer(), vsSoBlob->GetBufferSize());

	// Graphics root signature: descriptor table of 2 SRVs (t0, t1)
	D3D12_DESCRIPTOR_RANGE srvRange{};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 2;
	srvRange.BaseShaderRegister = 0;
	D3D12_ROOT_PARAMETER gfxParam{};
	gfxParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParam.DescriptorTable = { 1, &srvRange };
	gfxParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 1;
	rsDesc.pParameters = &gfxParam;
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	H6CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "serialize h6b rs");
	ComPtr<ID3D12RootSignature> gfxRs;
	H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&gfxRs)), "create h6b rs");

	D3D12_INPUT_ELEMENT_DESC il{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
		D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
	auto makeGfxPso = [&](ID3DBlob *ps, bool withDepth, UINT numRts) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = gfxRs.Get();
		pd.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		pd.InputLayout = { &il, 1 };
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.SampleMask = UINT_MAX;
		pd.SampleDesc.Count = 1;
		pd.NumRenderTargets = numRts;
		for (UINT i = 0; i < numRts; ++i)
			pd.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		for (UINT i = 0; i < numRts; ++i)
			pd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		if (withDepth) {
			pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
			pd.DepthStencilState.DepthEnable = TRUE;
			pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
			pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		}
		ComPtr<ID3D12PipelineState> pso;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), "create h6b gfx pso");
		return pso;
	};
	ComPtr<ID3D12PipelineState> psoPipeRt = makeGfxPso(psPipeRt.Get(), false, 1);
	ComPtr<ID3D12PipelineState> psoPipeO1 = makeGfxPso(psPipeO1.Get(), false, 2);
	ComPtr<ID3D12PipelineState> psoPipeDepth = makeGfxPso(psPipeDepth.Get(), true, 1);
	ComPtr<ID3D12PipelineState> psoStore = makeGfxPso(psStoreAndProps.Get(), false, 1);
	ComPtr<ID3D12PipelineState> psoCsChild = makeGfxPso(psCsChild.Get(), false, 1);

	// Stream-Output PSO (writes float4 POSITION to slot 0)
	D3D12_SO_DECLARATION_ENTRY soDecl{};
	soDecl.Stream = 0;
	soDecl.SemanticName = "SV_POSITION";
	soDecl.SemanticIndex = 0;
	soDecl.StartComponent = 0;
	soDecl.ComponentCount = 4;
	soDecl.OutputSlot = 0;
	UINT soStride = 16;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC soPsoDesc{};
	soPsoDesc.pRootSignature = gfxRs.Get();
	soPsoDesc.VS = { vsSoBlob->GetBufferPointer(), vsSoBlob->GetBufferSize() };
	soPsoDesc.InputLayout = { &il, 1 };
	soPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	soPsoDesc.SampleMask = UINT_MAX;
	soPsoDesc.SampleDesc.Count = 1;
	soPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	soPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	soPsoDesc.StreamOutput.pSODeclaration = &soDecl;
	soPsoDesc.StreamOutput.NumEntries = 1;
	soPsoDesc.StreamOutput.pBufferStrides = &soStride;
	soPsoDesc.StreamOutput.NumStrides = 1;
	soPsoDesc.StreamOutput.RasterizedStream = D3D12_SO_NO_RASTERIZED_STREAM;
	ComPtr<ID3D12PipelineState> psoSo;
	H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&soPsoDesc, IID_PPV_ARGS(&psoSo)), "create h6b so pso");

	// Fullscreen triangle at Z = 0.5 (so LESS depth test against 0.0 rejects it!)
	const H6VertexPos tri[3] = {
		{ -1.0f, -1.0f, 0.5f, 1.0f },
		{ -1.0f,  3.0f, 0.5f, 1.0f },
		{  3.0f, -1.0f, 0.5f, 1.0f },
	};
	ComPtr<ID3D12Resource> vbTri = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), sizeof(tri), tri);

	// Binary fixtures for local VB / CB / Structured / Key buffers
	const auto writeFloats = [&](const char *name, const std::vector<float> &vals) {
		std::ofstream f(dir / name, std::ios::binary | std::ios::trunc);
		f.write(reinterpret_cast<const char *>(vals.data()), static_cast<std::streamsize>(vals.size() * sizeof(float)));
	};
	writeFloats("vb_local.bin", { 42.5f, 1.0f, 2.0f, 3.0f });
	std::vector<float> cbFloats(64, 0.0f);
	cbFloats[0] = 99.25f;
	writeFloats("cb_local.bin", cbFloats);
	writeFloats("struct_buf.bin", { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.25f }); // 32 bytes, stride 16
	writeFloats("key_src.bin", { 123.5f, 456.25f, 0.0f, 0.0f });
	// Valid 4x4 RGBA8 DDS file for ResourceClearTex (backing file view for pre checktextureoverride)
	{
		uint32_t ddsHeader[32]{};
		ddsHeader[0] = 0x20534444u; // "DDS "
		ddsHeader[1] = 124u;        // DDS_HEADER.dwSize
		ddsHeader[2] = 0x1007u;     // DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT
		ddsHeader[3] = 4u;          // Height
		ddsHeader[4] = 4u;          // Width
		ddsHeader[5] = 16u;         // Pitch
		ddsHeader[19] = 32u;        // ddspf.dwSize
		ddsHeader[20] = 0x41u;      // DDPF_RGB | DDPF_ALPHAPIXELS
		ddsHeader[22] = 32u;        // RGBBitCount
		ddsHeader[23] = 0x000000FFu;
		ddsHeader[24] = 0x0000FF00u;
		ddsHeader[25] = 0x00FF0000u;
		ddsHeader[26] = 0xFF000000u;
		ddsHeader[27] = 0x1000u;    // DDSCAPS_TEXTURE
		std::vector<uint8_t> pixels(4 * 4 * 4, 0x80u);
		std::ofstream f(dir / "clear_tex.dds", std::ios::binary | std::ios::trunc);
		f.write(reinterpret_cast<const char *>(ddsHeader), sizeof(ddsHeader));
		f.write(reinterpret_cast<const char *>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
	}

	// Write custom compute HLSLs for Draw-triggered RunCustomCompute, [Key*], and [Present]
	WriteUtf8TextFile(dir / "h6b_cs_child.hlsl",
		"RWByteAddressBuffer outBuf : register(u0);\n"
		"[numthreads(1,1,1)] void main() { outBuf.Store(0, asuint(777.5f)); }\n");
	WriteUtf8TextFile(dir / "h6b_cs_key.hlsl",
		"RWByteAddressBuffer outBuf : register(u0);\n"
		"[numthreads(1,1,1)] void main() { outBuf.Store(0, asuint(321.25f)); }\n");
	WriteUtf8TextFile(dir / "h6b_cs_present.hlsl",
		"RWByteAddressBuffer outBuf : register(u0);\n"
		"[numthreads(1,1,1)] void main() { outBuf.Store(0, asuint(654.75f)); }\n");

	// Textures & descriptors for pipeline-to-pipeline RT/DSV + Clear tests
	ComPtr<ID3D12Resource> rtMain = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	ComPtr<ID3D12Resource> rtAux = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	ComPtr<ID3D12Resource> rtFromSrv = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	ComPtr<ID3D12Resource> dsFromSrv = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R32_TYPELESS,
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	ComPtr<ID3D12Resource> rtClear = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
	ComPtr<ID3D12Resource> vbSoTarget = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), 64,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	ComPtr<ID3D12Resource> callerSo1 = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), 64,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_STREAM_OUT);
	ComPtr<ID3D12Resource> callerSo1Cnt = CreateH6DefaultBuffer(ctx.wrappedDevice.Get(), 256,
		D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_STREAM_OUT);

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create h6b rtv heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvMain{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 0 * rtvInc };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvAux{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 1 * rtvInc };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvFromSrv{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 2 * rtvInc };
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvClear{ rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 3 * rtvInc };
	ctx.wrappedDevice->CreateRenderTargetView(rtMain.Get(), nullptr, rtvMain);
	ctx.wrappedDevice->CreateRenderTargetView(rtAux.Get(), nullptr, rtvAux);
	ctx.wrappedDevice->CreateRenderTargetView(rtFromSrv.Get(), nullptr, rtvFromSrv);
	ctx.wrappedDevice->CreateRenderTargetView(rtClear.Get(), nullptr, rtvClear);

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "create h6b dsv heap");
	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
	dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	ctx.wrappedDevice->CreateDepthStencilView(dsFromSrv.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "create h6b srv heap");
	const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_SHADER_RESOURCE_VIEW_DESC srvTexDesc{};
	srvTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvTexDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvTexDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvTexDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(rtFromSrv.Get(), &srvTexDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDepthDesc{};
	srvDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	srvDepthDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDepthDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDepthDesc.Texture2D.MipLevels = 1;
	ctx.wrappedDevice->CreateShaderResourceView(dsFromSrv.Get(), &srvDepthDesc,
		{ srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + srvInc });

	// Clear rtFromSrv to black and dsFromSrv to 0.0f (then transition both to PIXEL_SHADER_RESOURCE)
	{
		ctx.Reset();
		const float zero[4] = { 0, 0, 0, 0 };
		D3D12_RESOURCE_BARRIER b0{};
		b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b0.Transition = { rtFromSrv.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET };
		ctx.list->ResourceBarrier(1, &b0);
		ctx.list->ClearRenderTargetView(rtvFromSrv, zero, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
		D3D12_RESOURCE_BARRIER b1[2]{};
		b1[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1[0].Transition = { rtFromSrv.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		b1[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b1[1].Transition = { dsFromSrv.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(2, b1);
		ctx.ExecuteAndWait();
	}

	// Build main INI covering all H6b features!
	const auto mainIni = dir / "main_h6b.ini";
	{
		std::ostringstream ini;
		ini << "[Constants]\n"
			<< "global $c_w = 0\n"
			<< "global $c_h = 0\n"
			<< "global $c_sz = 0\n"
			<< "global $c_st = 0\n"
			<< "global $c_fmt = 0\n"
			<< "global $c_id = 0\n"
			<< "global $c_fid = 0\n"
			<< "global $so_mode = 0\n"
			<< "global $st_local_vb = -1\n"
			<< "global $st_local_cb = -1\n"
			<< "global $st_struct_ok = -1\n"
			<< "global $st_struct_oob = 999\n"
			<< "global $cb_sz = -99\n"
			<< "global $cb_id = 0\n"
			<< "global $uav_sz = -99\n"
			<< "global $uav_id = 0\n"
			<< "global $cs_sub_ran = 0\n"
			<< "global $clear_cto_pre = 0\n"
			<< "global $clear_cto_post = 0\n"
			<< "global $pool_copydesc_w = -1\n"
			<< "global $key_uav_val = -1\n"
			<< "global $key_copy_val = -1\n"
			<< "global $pres_cs_val = -1\n"
			<< "global $pres_copy_val = -1\n"
			<< "$c_w = ResourceMeta->Width\n"
			<< "$c_h = ResourceMeta->Height\n"
			<< "$c_sz = ResourceBufMeta->Size\n"
			<< "$c_st = ResourceBufMeta->Stride\n"
			<< "$c_fmt = ResourceMeta->Format\n"
			<< "$c_id = @ResourceMeta\n"
			<< "$c_fid = @FilterMeta\n"
			<< "[FilterMeta]\n"
			<< "match_format = DXGI_FORMAT_R8G8B8A8_UNORM\n"
			<< "[ResourceMeta]\n"
			<< "type = Texture2D\n"
			<< "width = 16\n"
			<< "height = 8\n"
			<< "format = DXGI_FORMAT_R8G8B8A8_UNORM\n"
			<< "[ResourceBufMeta]\n"
			<< "type = StructuredBuffer\n"
			<< "stride = 16\n"
			<< "byte_width = 128\n"
			<< "[ResourceSoRegion]\n"
			<< "type = Buffer\n"
			<< "stride = 16\n"
			<< "byte_width = 128\n"
			<< "[ResourceVbLocal]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "format = R32_FLOAT\n"
			<< "filename = vb_local.bin\n"
			<< "[ResourceCbLocal]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "format = R32_FLOAT\n"
			<< "filename = cb_local.bin\n"
			<< "[ResourceStructBuf]\n"
			<< "type = StructuredBuffer\n"
			<< "stride = 16\n"
			<< "filename = struct_buf.bin\n"
			<< "[ResourceUavLocal]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "byte_width = 64\n"
			<< "[ResourceChildOut]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "byte_width = 64\n"
			<< "[ResourceClearTex]\n"
			<< "type = Texture2D\n"
			<< "width = 4\n"
			<< "height = 4\n"
			<< "format = R8G8B8A8_UNORM\n"
			<< "filename = clear_tex.dds\n"
			<< "[ResourceClearCopy]\n"
			<< "[ResourceKeySrc]\n"
			<< "type = Buffer\n"
			<< "stride = 4\n"
			<< "format = R32_FLOAT\n"
			<< "filename = key_src.bin\n"
			<< "[ResourceKeyDst]\n"
			<< "[ResourceKeyUav]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "byte_width = 64\n"
			<< "[ResourcePresUav]\n"
			<< "type = RWByteAddressBuffer\n"
			<< "stride = 4\n"
			<< "byte_width = 64\n"
			<< "[ResourcePresCopy]\n"
			<< "[PoolCopyDesc]\n"
			<< "pool_size = 2\n"
			<< "[TextureOverrideClearTex]\n"
			<< "match_type = Texture2D\n"
			<< "match_width = 4\n"
			<< "match_height = 4\n"
			<< "pre $clear_cto_pre = 1\n"
			<< "post $clear_cto_post = 1\n"
			<< "[ClearRenderTargetView]\n"
			<< "pre checktextureoverride = ResourceClearTex\n"
			<< "post ResourceClearCopy = copy this\n"
			<< "[CommandListCsSub]\n"
			<< "$cs_sub_ran = 1\n"
			<< "[CustomShaderChildTest]\n"
			<< "cs = h6b_cs_child.hlsl\n"
			<< "run = CommandListCsSub\n"
			<< "cs-u0 = ResourceChildOut\n"
			<< "dispatch = 1, 1, 1\n"
			<< "handling = skip\n"
			<< "[CustomShaderKeyCs]\n"
			<< "cs = h6b_cs_key.hlsl\n"
			<< "cs-u0 = ResourceKeyUav\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[CustomShaderPresCs]\n"
			<< "cs = h6b_cs_present.hlsl\n"
			<< "cs-u0 = ResourcePresUav\n"
			<< "dispatch = 1, 1, 1\n"
			<< "[KeyGpuAction]\n"
			<< "key = F19\n"
			<< "run = CommandListKeyGpu\n"
			<< "[CommandListKeyGpu]\n"
			<< "ResourceKeyDst = copy ResourceKeySrc\n"
			<< "clear = ResourceKeyUav, 0x11223344\n"
			<< "run = CustomShaderKeyCs\n"
			<< "store = $key_uav_val, ResourceKeyUav, 0\n"
			<< "store = $key_copy_val, ResourceKeyDst, 1\n"
			<< "[Present]\n"
			<< "clear = ResourcePresUav, 0\n"
			<< "run = CustomShaderPresCs\n"
			<< "store = $pres_cs_val, ResourcePresUav, 0\n"
			<< "ResourcePresCopy = copy ResourceKeySrc\n"
			<< "store = $pres_copy_val, ResourcePresCopy, 0\n"
			<< "[ShaderOverridePipeRt]\n"
			<< "hash = " << HexHashH6A(psPipeRtHash) << "\n"
			<< "o0 = ps-t0\n"
			<< "[ShaderOverridePipeO1]\n"
			<< "hash = " << HexHashH6A(psPipeO1Hash) << "\n"
			<< "o0 = o1\n"
			<< "o1 = null\n"
			<< "[ShaderOverridePipeDepth]\n"
			<< "hash = " << HexHashH6A(psPipeDepthHash) << "\n"
			<< "oD = ps-t1\n"
			<< "[ShaderOverrideStoreProps]\n"
			<< "hash = " << HexHashH6A(psStoreHash) << "\n"
			<< "vb0 = ResourceVbLocal\n"
			<< "store = $st_local_vb, vb0, 0\n"
			<< "cs-cb0 = ResourceCbLocal\n"
			<< "store = $st_local_cb, cs-cb0, 0\n"
			<< "$cb_sz = cs-cb0->Size\n"
			<< "$cb_id = @cs-cb0\n"
			<< "cs-u0 = ResourceUavLocal\n"
			<< "$uav_sz = cs-u0->Size\n"
			<< "$uav_id = @cs-u0\n"
			<< "store = $st_struct_ok, ResourceStructBuf, 7\n"
			<< "store = $st_struct_oob, ResourceStructBuf, 8\n"
			<< "PoolCopyDesc[0] = copy_desc o0\n"
			<< "$pool_copydesc_w = PoolCopyDesc[0]->Width\n"
			<< "handling = skip\n"
			<< "[ShaderOverrideCsChild]\n"
			<< "hash = " << HexHashH6A(psCsChildHash) << "\n"
			<< "run = CustomShaderChildTest\n"
			<< "[ShaderOverrideSo]\n"
			<< "hash = " << HexHashH6A(vsSoHash) << "\n"
			<< "if $so_mode == 1\n"
			<< "  so0 = ResourceSoRegion->Region(16, 48)\n"
			<< "  so0 = unless_null ResourceDoesNotExist\n"
			<< "elif $so_mode == 2\n"
			<< "  so0 = vb1\n"
			<< "endif\n";
		WriteUtf8TextFile(mainIni, ini.str());
	}

	bool hasWarn = false, hasErr = false;
	H6Require(DX12ModRuntimeLoad(mainIni.c_str(), nullptr, &hasWarn, &hasErr, DX12ModLoadReason::UserReload),
		"H6b load main INI");
	DX12ModRefreshRuntimeStateAfterReload();
	H6Require(!hasErr, "H6b main INI loaded without errors");

	auto readVar = [](const wchar_t *name) {
		MigotoCommandVmUtils::State vm;
		return vm.Evaluate(name);
	};

	// 1. Verify [Constants] full property queries!
	H6Require(readVar(L"$c_w") == 16.0 && readVar(L"$c_h") == 8.0, "H6b [Constants] Resource->Width/Height");
	H6Require(readVar(L"$c_sz") == 128.0 && readVar(L"$c_st") == 16.0, "H6b [Constants] Resource->Size/Stride");
	H6Require(readVar(L"$c_fmt") == static_cast<double>(DXGI_FORMAT_R8G8B8A8_UNORM), "H6b [Constants] Resource->Format");
	H6Require(readVar(L"$c_id") != 0.0 && readVar(L"$c_fid") != 0.0, "H6b [Constants] @Resource and @Filter identity");

	// 2. Verify native [Present] compiled natively (NOT falling back to draw path)!
	H6Require(!DX12ModPresentReplacementPendingForCurrentPresent(),
		"H6b [Present] with clear + compute CustomShader + store + copy compiled natively");

	// 3. Execute WARP GPU passes for o0=ps-t0, o0=o1, oD=ps-t1, store/props/copy_desc, CsChild, Clear*, and SO!
	const float blackClear[4] = { 0, 0, 0, 0 };
	const float cyanClear[4] = { 0.0f, 1.0f, 1.0f, 1.0f };
	D3D12_VIEWPORT vp{ 0.f, 0.f, 4.f, 4.f, 0.f, 1.f };
	D3D12_RECT sc{ 0, 0, 4, 4 };
	D3D12_VERTEX_BUFFER_VIEW vbv{ vbTri->GetGPUVirtualAddress(), sizeof(tri), sizeof(H6VertexPos) };
	D3D12_VERTEX_BUFFER_VIEW vbvSoDst{ vbSoTarget->GetGPUVirtualAddress(), 64, 16 };
	ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };

	// 3a. o0 = ps-t0 (renders green into rtFromSrv!)
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtvMain, blackClear, 0, nullptr);
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoPipeRt.Get());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	{
		const auto px = ReadbackH6PixelRgba8(ctx, rtFromSrv.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		H6Require(px[0] == 0x00 && px[1] == 0xFF && px[2] == 0x00 && px[3] == 0xFF,
			"H6b o0 = ps-t0 rendered green directly into SRV texture");
	}

	// 3b. o0 = o1 (renders blue into rtAux!)
	ctx.Reset();
	const D3D12_CPU_DESCRIPTOR_HANDLE rts2[2] = { rtvMain, rtvAux };
	ctx.list->ClearRenderTargetView(rtvMain, blackClear, 0, nullptr);
	ctx.list->ClearRenderTargetView(rtvAux, blackClear, 0, nullptr);
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoPipeO1.Get());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(2, rts2, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	{
		const auto px = ReadbackH6PixelRgba8(ctx, rtAux.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
		H6Require(px[0] == 0x00 && px[1] == 0x00 && px[2] == 0xFF && px[3] == 0xFF,
			"H6b o0 = o1 rendered blue directly into caller RT1");
	}

	// 3c. oD = ps-t1 (dsFromSrv cleared to 0.0f rejects Z=0.5 triangle under LESS -> rtMain stays black!)
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtvMain, blackClear, 0, nullptr);
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->SetPipelineState(psoPipeDepth.Get());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	{
		const auto px = ReadbackH6PixelRgba8(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
		H6Require(px[0] == 0x00 && px[1] == 0x00 && px[2] == 0x00 && px[3] == 0x00,
			"H6b oD = ps-t1 bound SRV depth buffer and rejected Z=0.5 draw");
	}

	// 3d. store local overrides + structured bounds + cs-cb0/cs-u0 local props + Pool[0]=copy_desc o0 + CsChild + Clear*
	ctx.Reset();
	ctx.list->ClearRenderTargetView(rtvMain, blackClear, 0, nullptr);
	ctx.list->ClearRenderTargetView(rtvClear, cyanClear, 0, nullptr);
	ctx.list->SetDescriptorHeaps(1, heaps);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
	ctx.list->RSSetViewports(1, &vp);
	ctx.list->RSSetScissorRects(1, &sc);
	ctx.list->OMSetRenderTargets(1, &rtvMain, FALSE, nullptr);
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->SetPipelineState(psoStore.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.list->SetPipelineState(psoCsChild.Get());
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();

	H6Require(std::fabs(readVar(L"$st_local_vb") - 42.5) < 1e-4, "H6b store read locally overridden vb0 (42.5)");
	H6Require(std::fabs(readVar(L"$st_local_cb") - 99.25) < 1e-4, "H6b store read locally overridden cs-cb0 (99.25)");
	H6Require(std::fabs(readVar(L"$st_struct_ok") - 8.25) < 1e-4, "H6b store structured buffer in-bounds read (8.25)");
	H6Require(readVar(L"$st_struct_oob") == 0.0, "H6b store structured buffer cross-element OOB zero-filled destination");
	H6Require(readVar(L"$cb_sz") == 256.0 && readVar(L"$cb_id") != 0.0, "H6b locally bound cs-cb0->Size == 256 and @cs-cb0 != 0");
	H6Require(readVar(L"$uav_sz") == 64.0 && readVar(L"$uav_id") != 0.0, "H6b locally bound cs-u0->Size == 64 and @cs-u0 != 0");
	H6Require(readVar(L"$pool_copydesc_w") == 4.0, "H6b PoolCopyDesc[0] = copy_desc o0 matched RT0 width 4");
	H6Require(readVar(L"$cs_sub_ran") == 1.0, "H6b draw-triggered RunCustomCompute executed child CommandList");
	{
		const auto skipPx = ReadbackH6PixelRgba8(ctx, rtMain.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
		H6Require(skipPx[0] == 0 && skipPx[1] == 0 && skipPx[2] == 0 && skipPx[3] == 0,
			"H6b draw-triggered RunCustomCompute handling=skip suppressed caller draw");
	}
	H6Require(readVar(L"$clear_cto_pre") == 1.0 && readVar(L"$clear_cto_post") == 1.0,
		"H6b [ClearRenderTargetView] pre checktextureoverride ran both pre and post phases");
	{
		std::shared_ptr<const DX12TextureView> copiedClear;
		H6Require(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.wrappedDevice.Get(), nullptr, nullptr,
			L"ResourceClearCopy", copiedClear) == DX12NamedTextureResult::Resolved && copiedClear && copiedClear->resource,
			"H6b [ClearRenderTargetView] ResourceClearCopy = copy this captured cleared RT");
		const auto clearPx = ReadbackH6PixelRgba8(ctx, copiedClear->resource.Get(), DX12ModTextureReadState);
		H6Require(clearPx[0] == 0x00 && clearPx[1] == 0xFF && clearPx[2] == 0xFF && clearPx[3] == 0xFF,
			"H6b [ClearRenderTargetView] copied cyan pixel matches cleared RT");
	}

	// 3e. Stream-Output: so0 = ResourceSoRegion->Region(16, 48) + unless_null, and so0 = vb1
	MigotoCommandVmUtils::SetGlobal(L"$so_mode", 1.0);
	ctx.Reset();
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoSo.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	{
		ComPtr<ID3D12Resource> soBuf, soCnt;
		UINT64 soBytes = 0;
		D3D12_RESOURCE_STATES soRest = D3D12_RESOURCE_STATE_COMMON;
		H6Require(DX12EnsureNamedStreamOutputBuffer(ctx.wrappedDevice.Get(), L"ResourceSoRegion",
			soBuf, soCnt, soBytes, soRest) && soBuf, "H6b resolve ResourceSoRegion");
		const auto raw = ReadbackH6BufferBytes(ctx, soBuf.Get(), 64, soRest);
		float firstAt16 = 0.0f;
		std::memcpy(&firstAt16, raw.data() + 16, sizeof(firstAt16));
		H6Require(raw[0] == 0 && raw[15] == 0 && std::fabs(firstAt16 - (-1.0f)) < 1e-4,
			"H6b so0 = ResourceSoRegion->Region(16, 48) + unless_null wrote vertices starting at byte offset 16");
	}

	MigotoCommandVmUtils::SetGlobal(L"$so_mode", 2.0);
	ctx.Reset();
	D3D12_STREAM_OUTPUT_BUFFER_VIEW callerView1{ callerSo1->GetGPUVirtualAddress(), 64, callerSo1Cnt->GetGPUVirtualAddress() };
	ctx.list->SOSetTargets(1, 1, &callerView1);
	ctx.list->SetGraphicsRootSignature(gfxRs.Get());
	ctx.list->SetPipelineState(psoSo.Get());
	ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx.list->IASetVertexBuffers(0, 1, &vbv);
	ctx.list->IASetVertexBuffers(1, 1, &vbvSoDst);
	ctx.list->DrawInstanced(3, 1, 0, 0);
	ctx.ExecuteAndWait();
	{
		const auto raw = ReadbackH6BufferBytes(ctx, vbSoTarget.Get(), 48, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		float v0x = 0.0f, v1y = 0.0f;
		std::memcpy(&v0x, raw.data() + 0, sizeof(v0x));
		std::memcpy(&v1y, raw.data() + 20, sizeof(v1y));
		H6Require(std::fabs(v0x - (-1.0f)) < 1e-4 && std::fabs(v1y - 3.0f) < 1e-4,
			"H6b so0 = vb1 streamed vertex output directly into non-named vb1 buffer");
	}

	// 4. Verify [Key*] GPU execution & Native [Present] GPU execution with a real wrapped WARP swapchain!
	{
		ComPtr<IDXGIFactory4> wrappedFactory = factory;
		void *factoryPtr = wrappedFactory.Detach();
		H6Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &factoryPtr), "wrap DXGI factory for H6b");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(factoryPtr));

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 16;
		scDesc.Height = 16;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		ComPtr<IDXGISwapChain1> swapChain;
		H6CheckHr(wrappedFactory->CreateSwapChainForComposition(ctx.queue.Get(), &scDesc, nullptr, &swapChain),
			"create WARP composition swapchain for H6b");

		H6Require(DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListKeyGpu", false, 0, swapChain.Get()),
			"H6b RunKeyCommandPhase GPU batch executed");
		H6Require(std::fabs(readVar(L"$key_uav_val") - 321.25) < 1e-4,
			"H6b [Key*] GPU CustomShader compute + clear + store produced exact 321.25");
		H6Require(std::fabs(readVar(L"$key_copy_val") - 456.25) < 1e-4,
			"H6b [Key*] GPU ResourceKeyDst = copy ResourceKeySrc + store produced exact 456.25");

		DX12PresentCall presCall;
		DX12ModRunPresentPhase(swapChain.Get(), presCall, false);
		H6Require(std::fabs(readVar(L"$pres_cs_val") - 654.75) < 1e-4,
			"H6b native [Present] clear + compute CustomShader + store produced exact 654.75");
		H6Require(std::fabs(readVar(L"$pres_copy_val") - 123.5) < 1e-4,
			"H6b native [Present] ResourcePresCopy = copy ResourceKeySrc + store produced exact 123.5");
	}

	// Clean up loaded mod state before destroying local resources
	{
		const auto emptyIni = dir / "empty_h6b.ini";
		WriteUtf8TextFile(emptyIni, "[Constants]\n");
		DX12ModRuntimeLoad(emptyIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
		DX12ModRefreshRuntimeStateAfterReload();
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6b zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6b Outputs, Stream-Output, Store Readback, Local CBV/UAV, Clear, Key & Present GPU Parity");
}

void TestH6cResourcesHashingTrackingParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	H6GpuContext ctx(device);

	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12_parity_h6c_" + std::to_wstring(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const UINT64 savedResolution = DX12GetTextureMatchResolution();
	const int savedHashVersion = DX12GetTextureHashVersion();

	const auto readVar = [](const wchar_t *name) -> double {
		MigotoCommandVmUtils::State vm;
		return vm.Evaluate(name);
	};

	// --- 1. Resolution-relative texture desc hashing ('SRES', 'SR*2', 'SR*4', 'SR*8', 'SR/2') & texture_hash=0 3D truncation ---
	{
		DX12DeviceSettings sresCfg{};
		sresCfg.getResolutionFrom = DX12GetResolutionFrom::SwapChain;
		DX12DeviceConfig::Apply(sresCfg);
		D3D12_RESOURCE_DESC d2a{};
		d2a.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d2a.Width = 1280;
		d2a.Height = 720;
		d2a.DepthOrArraySize = 1;
		d2a.MipLevels = 1;
		d2a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d2a.SampleDesc.Count = 1;
		d2a.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

		D3D12_RESOURCE_DESC d2b = d2a;
		d2b.Width = 1920;
		d2b.Height = 1080;

		DX12SetTextureMatchResolution(0, 0);
		const uint32_t rawA = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2a, 0);
		const uint32_t rawB = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2b, 0);
		H6Require(rawA != 0 && rawB != 0 && rawA != rawB,
			"H6c 2D desc hashes differ when screen resolution is unset");

		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t sresA = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2a, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t sresB = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2b, 0);
		H6Require(sresA == sresB && sresA != rawA,
			"H6c 2D desc hash normalizes SRES consistently across 720p and 1080p");

		// Verify SR*2, SR*4, SR*8, SR/2 on 2D and SRES on 3D!
		D3D12_RESOURCE_DESC d2x2a = d2a; d2x2a.Width = 2560; d2x2a.Height = 1440;
		D3D12_RESOURCE_DESC d2x2b = d2b; d2x2b.Width = 3840; d2x2b.Height = 2160;
		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t sr2A = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2x2a, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t sr2B = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2x2b, 0);
		H6Require(sr2A == sr2B && sr2A != sresA, "H6c 2D desc hash normalizes SR*2");

		D3D12_RESOURCE_DESC d2halfA = d2a; d2halfA.Width = 640; d2halfA.Height = 360;
		D3D12_RESOURCE_DESC d2halfB = d2b; d2halfB.Width = 960; d2halfB.Height = 540;
		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t srHalfA = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2halfA, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t srHalfB = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(d2halfB, 0);
		H6Require(srHalfA == srHalfB && srHalfA != sresA, "H6c 2D desc hash normalizes SR/2");

		D3D12_RESOURCE_DESC d3a{};
		d3a.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3a.Width = 1280;
		d3a.Height = 720;
		d3a.DepthOrArraySize = 4;
		d3a.MipLevels = 1;
		d3a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d3a.SampleDesc.Count = 1;
		D3D12_RESOURCE_DESC d3b = d3a;
		d3b.Width = 1920;
		d3b.Height = 1080;
		DX12SetTextureMatchResolution(1280, 720);
		const uint32_t sres3A = DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3a, 0);
		DX12SetTextureMatchResolution(1920, 1080);
		const uint32_t sres3B = DX12TextureHashUtils::Dx11StyleTexture3DDescHash(d3b, 0);
		H6Require(sres3A == sres3B, "H6c 3D desc hash normalizes SRES across resolutions");

		// Legacy texture_hash=0 3D truncation (width*height*depth bytes = 4*4*2 = 32B out of 128B RGBA8)
		DX12SetTextureMatchResolution(0, 0);
		D3D12_RESOURCE_DESC d3Small{};
		d3Small.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		d3Small.Width = 4;
		d3Small.Height = 4;
		d3Small.DepthOrArraySize = 2;
		d3Small.MipLevels = 1;
		d3Small.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d3Small.SampleDesc.Count = 1;
		std::vector<uint8_t> volA(128, 0x11);
		std::vector<uint8_t> volB = volA;
		volB[96] = 0xEE; // past legacy 4*4*2 = 32 bytes!
		uint32_t h3v0a = 0, h3v0b = 0, h3v1a = 0, h3v1b = 0;
		DX12SetTextureHashVersion(0);
		H6Require(DX12TextureHashUtils::Texture3DTopMipHashFromSlices(d3Small, volA.data(), 16, 64, 16, 4, &h3v0a), "3D v0 A");
		H6Require(DX12TextureHashUtils::Texture3DTopMipHashFromSlices(d3Small, volB.data(), 16, 64, 16, 4, &h3v0b), "3D v0 B");
		H6Require(h3v0a == h3v0b, "H6c texture_hash=0 3D legacy truncation ignores bytes past W*H*D");
		DX12SetTextureHashVersion(1);
		H6Require(DX12TextureHashUtils::Texture3DTopMipHashFromSlices(d3Small, volA.data(), 16, 64, 16, 4, &h3v1a), "3D v1 A");
		H6Require(DX12TextureHashUtils::Texture3DTopMipHashFromSlices(d3Small, volB.data(), 16, 64, 16, 4, &h3v1b), "3D v1 B");
		H6Require(h3v1a != h3v1b, "H6c texture_hash=1 3D accurate hash covers full volume");
		DX12SetTextureHashVersion(savedHashVersion);
		DX12DeviceConfig::Reset();
	}

	// --- 2. Creation-time exact-hash [TextureOverride*] (Format, Width, Height, multiply, Iteration, override_byte_width, deny_cpu_read) ---
	{
		DX12SetTextureMatchResolution(64, 32);
		D3D12_RESOURCE_DESC targetTexDesc{};
		targetTexDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		targetTexDesc.Width = 64;
		targetTexDesc.Height = 32;
		targetTexDesc.DepthOrArraySize = 1;
		targetTexDesc.MipLevels = 1;
		targetTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		targetTexDesc.SampleDesc.Count = 1;
		targetTexDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		const uint32_t exactTexHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(targetTexDesc, 0);

		D3D12_RESOURCE_DESC targetBufDesc{};
		targetBufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		targetBufDesc.Width = 512;
		targetBufDesc.Height = 1;
		targetBufDesc.DepthOrArraySize = 1;
		targetBufDesc.MipLevels = 1;
		targetBufDesc.Format = DXGI_FORMAT_UNKNOWN;
		targetBufDesc.SampleDesc.Count = 1;
		targetBufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		const uint32_t exactBufHash = DX12TextureHashUtils::Dx11StyleBufferDescHash(
			targetBufDesc, static_cast<UINT>(D3D12_HEAP_TYPE_DEFAULT), 0);

		D3D12_RESOURCE_DESC targetCpuReadTexDesc{};
		targetCpuReadTexDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		targetCpuReadTexDesc.Width = 16;
		targetCpuReadTexDesc.Height = 16;
		targetCpuReadTexDesc.DepthOrArraySize = 1;
		targetCpuReadTexDesc.MipLevels = 1;
		targetCpuReadTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		targetCpuReadTexDesc.SampleDesc.Count = 1;
		const uint32_t exactDenyHash = DX12TextureHashUtils::Dx11StyleTexture2DDescHash(targetCpuReadTexDesc, 0);

		std::ostringstream ini;
		ini << "[TextureOverrideExactCreateLow]\n"
			<< "hash = " << std::hex << exactTexHash << "\n"
			<< "match_priority = 1\n"
			<< "Iteration = 2\n"
			<< "Format = R16G16B16A16_FLOAT\n"
			<< "width_multiply = 2\n"
			<< "height_multiply = 2\n\n"
			<< "[TextureOverrideExactCreateHigh]\n"
			<< "hash = " << std::hex << exactTexHash << "\n"
			<< "match_priority = 2\n"
			<< "Iteration = 2\n"
			<< "Format = R32G32B32A32_FLOAT\n\n"
			<< "[TextureOverrideExactBufResize]\n"
			<< "hash = " << std::hex << exactBufHash << "\n"
			<< "override_byte_width = 2048\n\n"
			<< "[TextureOverrideExactDenyCpuRead]\n"
			<< "hash = " << std::hex << exactDenyHash << "\n"
			<< "deny_cpu_read = 1\n";

		const auto iniPath = dir / "h6c_exact_create.ini";
		WriteUtf8TextFile(iniPath, ini.str());
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6c load exact creation override INI");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		ComPtr<ID3D12Resource> texIter1, texIter2, bufRes;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetTexDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texIter1)), "create tex iter 1");
		const auto d1 = texIter1->GetDesc();
		H6Require(d1.Width == 64 && d1.Height == 32 && d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM,
			"H6c exact-hash creation override skipped Iteration=1");

		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetTexDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texIter2)), "create tex iter 2");
		const auto d2 = texIter2->GetDesc();
		H6Require(d2.Width == 128 && d2.Height == 64 && d2.Format == DXGI_FORMAT_R32G32B32A32_FLOAT,
			"H6c exact-hash creation override applied multiply + priority Format on Iteration=2");

		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &targetBufDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&bufRes)), "create exact-hash resized buffer");
		H6Require(bufRes->GetDesc().Width == 2048,
			"H6c exact-hash buffer creation expanded override_byte_width to 2048");

		D3D12_HEAP_PROPERTIES customHeap{};
		customHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
		customHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
		customHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
		ComPtr<ID3D12Resource> denyTex;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&customHeap, D3D12_HEAP_FLAG_NONE, &targetCpuReadTexDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&denyTex)), "create exact-hash deny_cpu_read tex");
		std::vector<uint8_t> readDst(16 * 16 * 4, 0);
		H6Require(denyTex->ReadFromSubresource(readDst.data(), 16 * 4, 16 * 16 * 4, 0, nullptr) == E_ACCESSDENIED,
			"H6c exact-hash deny_cpu_read=1 blocked ReadFromSubresource");
	}

	// --- 3. Parse-time duplicate hash conflict warning, override_byte_width max propagation, CB bind_flags rejection & transitive ref propagation ---
	{
		std::string iniText =
			"[Constants]\n"
			"global $src_flags = 0\n"
			"global $mid_flags = 0\n"
			"global $pool_flags = 0\n"
			"global $cb_root_flags = 0\n"
			"global $cb_bad_flags = 0\n"
			"$src_flags = ResourceRefSrc->BindFlags\n"
			"$mid_flags = ResourceRefMid->BindFlags\n"
			"$pool_flags = PoolRefSrc[0]->BindFlags\n"
			"$cb_root_flags = ResourceCbRoot->BindFlags\n"
			"$cb_bad_flags = ResourceBadCb->BindFlags\n"
			"\n"
			"[ResourceBadCb]\n"
			"type = Buffer\n"
			"bind_flags = constant_buffer shader_resource\n"
			"\n"
			"[ResourceCbStrip]\n"
			"type = Buffer\n"
			"bind_flags = constant_buffer\n"
			"misc_flags = buffer_structured buffer_allow_raw_views\n"
			"\n"
			"[ResourceRefSrc]\n"
			"type = Texture2D\n"
			"[ResourceRefMid]\n"
			"type = Texture2D\n"
			"[ResourceRefDst]\n"
			"type = Texture2D\n"
			"[ResourceCbRoot]\n"
			"type = Buffer\n"
			"bind_flags = constant_buffer\n"
			"[ResourceRtAlias]\n"
			"type = Buffer\n"
			"\n"
			"[PoolRefSrc]\n"
			"pool_size = 2\n"
			"type = Texture2D\n"
			"[PoolRefDst]\n"
			"pool_size = 2\n"
			"type = Texture2D\n"
			"\n"
			"[CommandListPropagate]\n"
			"ResourceRefMid = ref ResourceRefSrc\n"
			"ResourceRefDst = ref ResourceRefMid\n"
			"o0 = ResourceRefDst\n"
			"PoolRefDst = PoolRefSrc\n"
			"o0 = PoolRefDst[0]\n"
			"ResourceRtAlias = ref ResourceCbRoot\n"
			"o0 = ResourceRtAlias\n"
			"\n"
			"[TextureOverrideDupA]\n"
			"hash = aabbcc01\n"
			"[TextureOverrideDupB]\n"
			"hash = aabbcc01\n"
			"\n"
			"[TextureOverrideDupAllowedA]\n"
			"hash = aabbcc02\n"
			"allow_duplicate_hash = true\n"
			"[TextureOverrideDupAllowedB]\n"
			"hash = aabbcc02\n"
			"allow_duplicate_hash = true\n"
			"\n"
			"[TextureOverrideVlrSmall]\n"
			"hash = aabbcc03\n"
			"match_priority = 0\n"
			"override_byte_width = 1024\n"
			"[TextureOverrideVlrBig]\n"
			"hash = aabbcc03\n"
			"match_priority = 1\n"
			"override_byte_width = 4096\n";

		const auto iniPath = dir / "h6c_validation_flags.ini";
		WriteUtf8TextFile(iniPath, iniText);

		// Parse directly to inspect exact warnings, misc stripping, and override_byte_width propagation.
		Bunny::MigotoIniLoadResult docLoad;
		H6Require(Bunny::MigotoIniLoader::LoadWithIncludes(iniPath.c_str(), &docLoad), "H6c parse INI doc");
		Bunny::ResourceMap parsedRes;
		Bunny::FileTexturePoolMap parsedPools;
		MigotoCommandVmUtils::GlobalVariables dummyGlobals;
		std::vector<std::wstring> parseWarnings;
		Bunny::MigotoResourceParser::ParseSections(docLoad.document, parsedRes, Bunny::TextureColorSpace::Automatic, 0,
			dummyGlobals, parseWarnings, &parsedPools);

		bool sawBadCbWarn = false;
		for (const auto &w : parseWarnings) {
			if (w.find(L"Cannot combine constant-buffer and other bind flags") != std::wstring::npos &&
				w.find(L"ResourceBadCb") != std::wstring::npos)
				sawBadCbWarn = true;
		}
		H6Require(sawBadCbWarn, "H6c [ResourceBadCb] CB+SRV bind_flags emitted DX11 conflict warning");
		H6Require(parsedRes.at(L"ResourceBadCb").bindFlagsMask == 0,
			"H6c [ResourceBadCb] rejected invalid combined CB bind_flags without mutation");
		H6Require(parsedRes.at(L"ResourceCbStrip").bindFlagsMask == static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER) &&
			(parsedRes.at(L"ResourceCbStrip").miscFlagsMask &
				(static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured) |
				 static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews))) == 0,
			"H6c [ResourceCbStrip] stripped BufferStructured and BufferAllowRawViews from CB");

		Bunny::TextureOverrideMap parsedTos;
		std::vector<std::wstring> toWarnings;
		Bunny::IniNumericParseContext toCtx{ 0, &dummyGlobals, &toWarnings, true };
		Bunny::MigotoTextureOverrideParser::ParseSections(docLoad.document, &parsedTos, &toWarnings, toCtx);
		bool sawDupConflict = false;
		bool sawAllowedConflict = false;
		for (const auto &w : toWarnings) {
			if (w.find(L"Duplicate TextureOverride hash=aabbcc01") != std::wstring::npos)
				sawDupConflict = true;
			if (w.find(L"Duplicate TextureOverride hash=aabbcc02") != std::wstring::npos)
				sawAllowedConflict = true;
		}
		H6Require(sawDupConflict && !sawAllowedConflict,
			"H6c duplicate TextureOverride hash warns when unguarded and suppresses with allow_duplicate_hash=true");
		const auto &vlrBucket = parsedTos.at(0xaabbcc03u);
		H6Require(vlrBucket.size() == 2 &&
			vlrBucket[0].overrideByteWidth == 4096 &&
			vlrBucket[1].overrideByteWidth == 4096,
			"H6c cross-section override_byte_width max (4096) propagated to all sections sharing hash");

		// Now load through full DX12ModRuntimeLoad to verify transitive ref-chain bind_flags propagation + CB rejection!
		bool loadWarnings = false;
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, &loadWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H6c full load transitive bind_flags INI");
		DX12ModRefreshRuntimeStateAfterReload();
		H6Require(loadWarnings, "H6c full load reported CB bind-flag conflict warnings");
		const double rtFlag = static_cast<double>(static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET));
		const double cbFlag = static_cast<double>(static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER));
		H6Require(std::fabs(readVar(L"$src_flags") - rtFlag) < 0.5 &&
			std::fabs(readVar(L"$mid_flags") - rtFlag) < 0.5,
			"H6c transitive ref chain propagated RENDER_TARGET from Dst -> Mid -> Src");
		H6Require(std::fabs(readVar(L"$pool_flags") - rtFlag) < 0.5,
			"H6c pool proxy chain propagated RENDER_TARGET from PoolRefDst -> PoolRefSrc");
		H6Require(std::fabs(readVar(L"$cb_root_flags") - cbFlag) < 0.5,
			"H6c CB conflict on ref chain preserved CONSTANT_BUFFER without combining RENDER_TARGET");
		H6Require(std::fabs(readVar(L"$cb_bad_flags") - 0.0) < 0.5,
			"H6c invalid [ResourceBadCb] bind_flags remained 0 in [Constants]");
	}

	// --- 4. track_region_hashes=1 sub-region IB/VB matching & draw-context FuzzyNumericMatch expressions ---
	{
		const uint16_t ibData[6] = { 0, 1, 2, 10, 11, 12 };
		const float vbData[6 * 4] = {
			-1.f, -1.f, 0.f, 1.f,   1.f, -1.f, 0.f, 1.f,   0.f, 1.f, 0.f, 1.f,
			 2.f,  3.f, 4.f, 5.f,   6.f,  7.f, 8.f, 9.f,  10.f, 11.f, 12.f, 13.f,
		};

		const uint32_t ibReg1 = crc32c_append(0, reinterpret_cast<const uint8_t *>(ibData), 3 * sizeof(uint16_t));
		const uint32_t ibReg2 = crc32c_append(0, reinterpret_cast<const uint8_t *>(ibData + 3), 3 * sizeof(uint16_t));
		const uint32_t vbReg2 = crc32c_append(0, reinterpret_cast<const uint8_t *>(vbData + 12), 3 * 16);
		H6Require(ibReg1 != 0 && ibReg2 != 0 && ibReg1 != ibReg2 && vbReg2 != 0,
			"H6c sub-region CRCs computed distinctly");

		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "track_region_hashes = 1\n\n"
			<< "[Constants]\n"
			<< "global $region_hit = 0\n"
			<< "global $fuzzy_draw_hit = 0\n\n"
			<< "[TextureOverrideIbReg1]\n"
			<< "hash = " << std::hex << ibReg1 << "\n"
			<< "$region_hit = 1\n\n"
			<< "[TextureOverrideIbReg2]\n"
			<< "hash = " << std::hex << ibReg2 << "\n"
			<< "$region_hit = 2\n\n"
			<< "[TextureOverrideVbReg2]\n"
			<< "hash = " << std::hex << vbReg2 << "\n"
			<< "$region_hit = 3\n\n"
			<< "[TextureOverrideFuzzyDraw]\n"
			<< "match_vertex_count = >= res_width / 2\n"
			<< "match_first_index = res_height * 2\n"
			<< "match_instance_count = ! 0\n"
			<< "$fuzzy_draw_hit = 1\n";

		const auto iniPath = dir / "h6c_region_fuzzy_draw.ini";
		WriteUtf8TextFile(iniPath, ini.str());
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6c load track_region_hashes + fuzzy draw INI");
		DX12ModRefreshRuntimeStateAfterReload();
		H6Require(DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed),
			"H6c track_region_hashes=1 published to DX12HotPathState");

		// Create & Map/Unmap upload buffers AFTER track_region_hashes=1 is active so
		// production Map/Unmap capture populates the buffer content cache automatically.
		D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
		D3D12_RESOURCE_DESC ibDesc{};
		ibDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		ibDesc.Width = 256;
		ibDesc.Height = 1;
		ibDesc.DepthOrArraySize = 1;
		ibDesc.MipLevels = 1;
		ibDesc.SampleDesc.Count = 1;
		ibDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> ibRes, vbRes;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &ibDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibRes)), "create H6c IB");
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &ibDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vbRes)), "create H6c VB");

		void *mapped = nullptr;
		H6CheckHr(ibRes->Map(0, nullptr, &mapped), "map H6c IB");
		std::memset(mapped, 0, 256);
		std::memcpy(mapped, ibData, sizeof(ibData));
		ibRes->Unmap(0, nullptr);

		H6CheckHr(vbRes->Map(0, nullptr, &mapped), "map H6c VB");
		std::memset(mapped, 0, 256);
		std::memcpy(mapped, vbData, sizeof(vbData));
		vbRes->Unmap(0, nullptr);

		DX12IaHashState iaState{};
		iaState.hasIndexBuffer = true;
		iaState.indexView = { ibRes->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT };
		iaState.indexHash = DX12HashIaBufferContentView(iaState.indexView.BufferLocation, iaState.indexView.SizeInBytes, 0, DXGI_FORMAT_R16_UINT, 0);
		DX12IaBufferHash vbEntry{};
		vbEntry.slot = 0;
		vbEntry.vertexView = { vbRes->GetGPUVirtualAddress(), sizeof(vbData), 16 };
		vbEntry.hash = DX12HashIaBufferContentView(vbEntry.vertexView.BufferLocation, vbEntry.vertexView.SizeInBytes, 16, 0, 0);
		iaState.vertexBuffers.push_back(vbEntry);

		Bunny::CommandListTarget ibTarget{};
		ibTarget.kind = Bunny::CommandListTargetKind::IndexBuffer;
		Bunny::CommandListTarget vbTarget{};
		vbTarget.kind = Bunny::CommandListTargetKind::VertexBuffer;
		vbTarget.slot = 0;

		std::vector<DX12TextureOverrideMatch> matches;
		H6Require(FindTargetTextureOverride(nullptr, iaState, ibTarget, 0, 3, 1, 0, 0, 0, &matches) &&
			matches.size() == 1 && matches[0].config->section == L"TextureOverrideIbReg1",
			"H6c track_region_hashes=1 matched IB sub-region 1 (firstIndex=0, count=3)");
		H6Require(FindTargetTextureOverride(nullptr, iaState, ibTarget, 0, 3, 1, 0, 3, 0, &matches) &&
			matches.size() == 1 && matches[0].config->section == L"TextureOverrideIbReg2",
			"H6c track_region_hashes=1 matched IB sub-region 2 (firstIndex=3, count=3)");
		H6Require(FindTargetTextureOverride(nullptr, iaState, vbTarget, 3, 0, 1, 3, 0, 0, &matches) &&
			matches.size() == 1 && matches[0].config->section == L"TextureOverrideVbReg2",
			"H6c track_region_hashes=1 matched VB sub-region 2 (firstVertex=3, count=3)");

		// Verify FuzzyNumericMatch draw-context expressions react immediately to swap-chain resolution!
		DX12SetTextureMatchResolution(1280, 720);
		const auto hasFuzzyMatch = [&](uint32_t vc, uint32_t fi, uint32_t inst) {
			std::vector<DX12TextureOverrideMatch> m;
			FindTargetTextureOverride(nullptr, iaState, ibTarget, vc, 0, inst, 0, fi, 0, &m);
			for (const auto &entry : m)
				if (entry.config && entry.config->section == L"TextureOverrideFuzzyDraw")
					return true;
			return false;
		};
		H6Require(hasFuzzyMatch(640, 1440, 1), "H6c FuzzyNumericMatch draw-context matched at 720p (640 >= 640, 1440 == 1440, 1 != 0)");
		H6Require(!hasFuzzyMatch(639, 1440, 1), "H6c FuzzyNumericMatch rejected vertexCount=639 < 640");
		H6Require(!hasFuzzyMatch(640, 1440, 0), "H6c FuzzyNumericMatch rejected instanceCount=0 (! 0)");
		DX12SetTextureMatchResolution(1920, 1080);
		H6Require(!hasFuzzyMatch(640, 1440, 1), "H6c FuzzyNumericMatch invalidated cache on resolution change to 1080p");
		H6Require(hasFuzzyMatch(960, 2160, 2), "H6c FuzzyNumericMatch matched at 1080p (960 >= 960, 2160 == 2160)");
	}

	// --- 5. track_texture_updates = 2 vs 0 vs 1 & hash_contaminated flags ('M'/'U'/'C'/'S') ---
	{
		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rtDesc{};
		rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rtDesc.Width = 16;
		rtDesc.Height = 16;
		rtDesc.DepthOrArraySize = 1;
		rtDesc.MipLevels = 1;
		rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rtDesc.SampleDesc.Count = 1;
		rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rtTex, srcTex;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "create H6c RT tex");
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
			D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&srcTex)), "create H6c src tex");
		ID3D12Resource *rawRt = DX12WrapperRuntimeUtils::UnwrapResource(rtTex.Get());

		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
		rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvHeapDesc.NumDescriptors = 1;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "create H6c RTV heap");
		const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvCpu);

		const UINT64 prevHookFlags = DX12HotPathState::HookWorkFlags.exchange(
			DX12HotPathState::FLAG_HUNT_ENABLED | DX12HotPathState::FLAG_NEEDS_MOD_WORK,
			std::memory_order_acq_rel);

		// 5a. track_texture_updates = 2: ClearRenderTargetView preserves cached hash AND suppresses contamination!
		DX12HotPathState::trackTextureUpdates.store(2, std::memory_order_relaxed);
		DX12ForgetResourceHashContamination(rawRt);
		DX12CacheTextureHash(rawRt, 0x13572468u, &rtDesc, "h6c_seed");
		{
			ctx.Reset();
			const float clearColor[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
			ctx.list->ClearRenderTargetView(rtvCpu, clearColor, 0, nullptr);
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.list->CopyResource(rtTex.Get(), srcTex.Get());
			std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.ExecuteAndWait();
		}
		uint32_t queriedHash = 0;
		H6Require(DX12TryGetTextureHash(rawRt, &queriedHash) && queriedHash == 0x13572468u,
			"H6c track_texture_updates=2 preserved cached hash across ClearRTV and CopyResource");
		uint32_t contamFlags = 0;
		bool contaminated = false;
		DX12GetResourceHashContamination(rawRt, &contamFlags, &contaminated);
		H6Require(contamFlags == 0 && !contaminated,
			"H6c track_texture_updates=2 suppressed hash contamination tracking");

		// 5b. track_texture_updates = 0: preserves cached hash AND records 'C'/'S' contamination!
		DX12HotPathState::trackTextureUpdates.store(0, std::memory_order_relaxed);
		{
			ctx.Reset();
			const float clearColor[4] = { 0.4f, 0.5f, 0.6f, 1.0f };
			ctx.list->ClearRenderTargetView(rtvCpu, clearColor, 0, nullptr);
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition = { rtTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.list->CopyResource(rtTex.Get(), srcTex.Get());
			D3D12_TEXTURE_COPY_LOCATION dstLoc{ rtTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ srcTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_BOX box{ 0, 0, 0, 4, 4, 1 };
			ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
			std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &toCopy);
			ctx.ExecuteAndWait();
		}
		H6Require(DX12TryGetTextureHash(rawRt, &queriedHash) && queriedHash == 0x13572468u,
			"H6c track_texture_updates=0 preserved cached hash across ClearRTV/Copy");
		uint32_t origHash = 0;
		H6Require(DX12GetResourceHashContamination(rawRt, &contamFlags, &contaminated, &origHash) &&
			contaminated && origHash == 0x13572468u &&
			(contamFlags & DX12HashContaminationCopy) != 0 &&
			(contamFlags & DX12HashContaminationCopySubresource) != 0,
			"H6c track_texture_updates=0 recorded C and S contamination flags with origHash");
		H6Require(DX12FormatHashContaminationTag(contamFlags, contaminated) == "=!CS!",
			"H6c DX12FormatHashContaminationTag formatted =!CS!");

		// 5c. track_texture_updates = 1: ClearRenderTargetView invalidates cached hash!
		DX12HotPathState::trackTextureUpdates.store(1, std::memory_order_relaxed);
		{
			ctx.Reset();
			const float clearColor[4] = { 0.7f, 0.8f, 0.9f, 1.0f };
			ctx.list->ClearRenderTargetView(rtvCpu, clearColor, 0, nullptr);
			ctx.ExecuteAndWait();
		}
		H6Require(!DX12TryGetTextureHash(rawRt, &queriedHash),
			"H6c track_texture_updates=1 invalidated cached texture hash on ClearRenderTargetView");

		DX12HotPathState::HookWorkFlags.store(prevHookFlags, std::memory_order_release);
	}

	// --- 6. DX12DHashReadPolicy::Live cache protection & deferred TextureUploadTracking fidelity ---
	{
		DX12DHashSetActive(true);
		DX12DHashClearCache();

		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
		D3D12_RESOURCE_DESC mipDesc{};
		mipDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		mipDesc.Width = 16;
		mipDesc.Height = 16;
		mipDesc.DepthOrArraySize = 1;
		mipDesc.MipLevels = 2;
		mipDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		mipDesc.SampleDesc.Count = 1;

		ComPtr<ID3D12Resource> texSrc, texDst;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &mipDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texSrc)), "create H6c mip texSrc");
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&defaultHeap, D3D12_HEAP_FLAG_NONE, &mipDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texDst)), "create H6c mip texDst");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
		UINT numRows[2]{};
		UINT64 rowBytes[2]{};
		UINT64 totalBytes = 0;
		ctx.nativeDevice->GetCopyableFootprints(&mipDesc, 0, 2, 0, fp, numRows, rowBytes, &totalBytes);

		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = totalBytes;
		upDesc.Height = 1;
		upDesc.DepthOrArraySize = 1;
		upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1;
		upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> upBufA, upBufB;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBufA)), "create upBufA");
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBufB)), "create upBufB");

		const auto fillGrad = [&](ID3D12Resource *buf, bool invert) {
			uint8_t *p = nullptr;
			H6CheckHr(buf->Map(0, nullptr, reinterpret_cast<void **>(&p)), "map grad upload");
			for (UINT m = 0; m < 2; ++m) {
				const UINT w = 16u >> m;
				const UINT h = 16u >> m;
				for (UINT y = 0; y < h; ++y) {
					uint8_t *row = p + fp[m].Offset + y * fp[m].Footprint.RowPitch;
					for (UINT x = 0; x < w; ++x) {
						const uint8_t v = static_cast<uint8_t>(invert ? (255u - (x * 255u) / (w - 1u)) : ((x * 255u) / (w - 1u)));
						row[x * 4 + 0] = v;
						row[x * 4 + 1] = v;
						row[x * 4 + 2] = v;
						row[x * 4 + 3] = 255;
					}
				}
			}
			buf->Unmap(0, nullptr);
		};
		fillGrad(upBufA.Get(), false); // L->R gradient (!= UINT64_MAX)
		fillGrad(upBufB.Get(), true);  // R->L gradient (== UINT64_MAX)

		// 6a. Partial CopyTextureRegion recorded on command list must be DEFERRED until ExecuteCommandLists
		//     AND must NOT mark an uninitialized mip 0 as uploaded!
		uint64_t rGen = 0;
		std::vector<uint64_t> subGens;
		{
			ctx.Reset();
			D3D12_TEXTURE_COPY_LOCATION dst{ texSrc.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
			D3D12_TEXTURE_COPY_LOCATION src{ upBufA.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[0] } };
			D3D12_BOX partialBox{ 0, 0, 0, 4, 4, 1 };
			ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &partialBox);

			// BEFORE ExecuteCommandLists: texSrc resourceGeneration must still be 0!
			H6Require(DX12DHashGetUploadStateSnapshot(texSrc.Get(), &rGen, &subGens) && rGen == 0,
				"H6c TextureUploadTracking deferred CopyTextureRegion until ExecuteCommandLists");

			// Upload FULL mip 1 on the same command list.
			D3D12_TEXTURE_COPY_LOCATION dst1{ texSrc.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 1 } };
			D3D12_TEXTURE_COPY_LOCATION src1{ upBufA.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[1] } };
			ctx.list->CopyTextureRegion(&dst1, 0, 0, 0, &src1, nullptr);

			D3D12_RESOURCE_BARRIER toCopySrc{};
			toCopySrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopySrc.Transition = { texSrc.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
			ctx.list->ResourceBarrier(1, &toCopySrc);

			// CopyResource texSrc -> texDst: must propagate (mip0=0, mip1>0) rather than marking both uploaded!
			ctx.list->CopyResource(texDst.Get(), texSrc.Get());

			D3D12_RESOURCE_BARRIER toSrv[2]{};
			toSrv[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toSrv[0].Transition = { texSrc.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			toSrv[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toSrv[1].Transition = { texDst.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
			ctx.list->ResourceBarrier(2, toSrv);
			ctx.ExecuteAndWait();
		}

		H6Require(DX12DHashGetUploadStateSnapshot(texSrc.Get(), &rGen, &subGens) &&
			subGens.size() == 2 && subGens[0] == 0 && subGens[1] > 0,
			"H6c partial CopyTextureRegion kept uninitialized mip 0 at gen 0 while full mip 1 became uploaded");
		H6Require(DX12DHashGetUploadStateSnapshot(texDst.Get(), &rGen, &subGens) &&
			subGens.size() == 2 && subGens[0] == 0 && subGens[1] > 0,
			"H6c CopyResource propagated per-subresource uploaded state (mip0=0, mip1>0) to texDst");

		// 6b. DX12DHashReadPolicy::Live MUST NOT pollute the cached dHash entry!
		uint64_t initialCached = 0;
		H6Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texSrc.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &initialCached, 1, 1, DX12DHashReadPolicy::Cached),
			"H6c seed cached dHash for mip 1 (L->R)");
		H6Require(initialCached != UINT64_MAX, "H6c initial L->R gradient dHash != UINT64_MAX");

		// Overwrite mip 1 with R->L gradient (UINT64_MAX)
		{
			ctx.Reset();
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition = { texSrc.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
			ctx.list->ResourceBarrier(1, &b);
			D3D12_TEXTURE_COPY_LOCATION dst1{ texSrc.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 1 } };
			D3D12_TEXTURE_COPY_LOCATION src1{ upBufB.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp[1] } };
			ctx.list->CopyTextureRegion(&dst1, 0, 0, 0, &src1, nullptr);
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			ctx.list->ResourceBarrier(1, &b);
			ctx.ExecuteAndWait();
		}

		// Call Live FIRST, then Cached SECOND with allowRehash=false!
		uint64_t liveHash = 0, cachedAfterLive = 0;
		H6Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texSrc.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &liveHash, 1, 1, DX12DHashReadPolicy::Live),
			"H6c Live dHash read after overwrite");
		H6Require(DX12DHashGetForTexture(ctx.wrappedDevice.Get(), texSrc.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true, 0, false, &cachedAfterLive, 1, 1, DX12DHashReadPolicy::Cached),
			"H6c Cached dHash read AFTER Live read");
		H6Require(liveHash == UINT64_MAX && cachedAfterLive == initialCached,
			"H6c DX12DHashReadPolicy::Live returned fresh GPU hash without overwriting cached entry");

		DX12DHashSetActive(false);
		DX12DHashClearCache();
		DX12DHashResetDeviceContext();
	}

	// Restore globals & clean up mod state before tearing down device
	DX12SetTextureMatchResolution(
		static_cast<UINT>(savedResolution >> 32),
		static_cast<UINT>(savedResolution & 0xFFFFFFFFu));
	DX12SetTextureHashVersion(savedHashVersion);
	{
		const auto emptyIni = dir / "empty_h6c.ini";
		WriteUtf8TextFile(emptyIni, "[Constants]\n");
		DX12ModRuntimeLoad(emptyIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
		DX12ModRefreshRuntimeStateAfterReload();
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6c zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6c Resources, Resolution-Relative Hashing, Exact Creation, Region Hashing & Upload Tracking Parity");
}

static ComPtr<ID3DBlob> H6dCompileHlsl(const char *source, const char *entry, const char *profile)
{
	ComPtr<ID3DBlob> blob, errors;
	const HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr,
		entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
	if (FAILED(hr) || !blob) {
		if (errors && errors->GetBufferSize())
			std::fprintf(stderr, "H6d HLSL compile error (%s): %.*s\n", profile,
				static_cast<int>(errors->GetBufferSize()),
				static_cast<const char *>(errors->GetBufferPointer()));
		H6Require(false, "H6d D3DCompile failed");
	}
	return blob;
}

static std::array<uint8_t, 4> H6dReadbackRgba8Pixel(
	H6GpuContext &ctx, ID3D12Resource *rt, UINT x, UINT y,
	D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_RENDER_TARGET)
{
	const auto desc = rt->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT rows = 0;
	UINT64 rowBytes = 0, totalBytes = 0;
	ctx.wrappedDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);

	D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = (std::max)(UINT64{256}, totalBytes);
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> readback;
	H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)), "H6d create readback");

	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { rt, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_SOURCE };
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION src{ rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
	D3D12_TEXTURE_COPY_LOCATION dst{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { fp } };
	ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { rt, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, currentState };
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.ExecuteAndWait();

	void *mapped = nullptr;
	const D3D12_RANGE rd{ 0, static_cast<SIZE_T>(totalBytes) }, noWr{};
	H6CheckHr(readback->Map(0, &rd, &mapped), "H6d map readback");
	const auto *base = static_cast<const uint8_t *>(mapped) + fp.Offset + static_cast<SIZE_T>(y) * fp.Footprint.RowPitch + static_cast<SIZE_T>(x) * 4u;
	std::array<uint8_t, 4> px{ base[0], base[1], base[2], base[3] };
	readback->Unmap(0, &noWr);
	return px;
}

static bool H6dFileHasBytes(const std::filesystem::path &p, const void *expected, size_t size)
{
	std::ifstream in(p, std::ios::binary);
	if (!in)
		return false;
	std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	return data.size() == size && std::memcmp(data.data(), expected, size) == 0;
}

static void TestH6dShadersCustomShaderParity(ID3D12Device *device)
{
	H6GpuContext ctx(device);
	auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(ctx.wrappedDevice.Get()));
	const std::filesystem::path dir =
		std::filesystem::temp_directory_path() / ("dx12_h6d_parity_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	const bool savedDiskCache = Bunny::DX12CustomShaderCompile::IsDiskCacheEnabled();
	const int savedIncludeMode = Bunny::DX12CustomShaderCompile::GetIncludeMode();
	const auto savedExportCfg = DX12GetShaderExportConfig();

	// =========================================================================
	// Part 1: Standalone CustomShader (sampler=null + declared s0 + root constants,
	//         stencil fields, mask-alone BlendEnable=TRUE)
	// =========================================================================
	{
		const auto csDir = dir / "standalone";
		std::filesystem::create_directories(csDir, ec);
		WriteUtf8TextFile(csDir / "vs_rc.txt",
			"cbuffer RC : register(b0) { float4 rc; };\n"
			"float4 main(uint id : SV_VertexID) : SV_Position {\n"
			"    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
			"    return float4(p, 0.0, 1.0);\n"
			"}\n");
		WriteUtf8TextFile(csDir / "ps_rc_s0.fx",
			"Texture2D<float4> t0 : register(t0);\n"
			"SamplerState s0 : register(s0);\n"
			"cbuffer RC : register(b0) { float4 rc; };\n"
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"    return t0.Sample(s0, float2(0.5, 0.5)) + rc;\n"
			"}\n");

		Bunny::DX12CustomShaderElementSpec spec{};
		spec.section = L"CustomShaderH6dStandalone";
		spec.sourceDir = csDir.wstring();
		spec.hasStage[0] = true;
		spec.stageFiles[0] = L"vs_rc.txt";
		spec.hasStage[4] = true;
		spec.stageFiles[4] = L"ps_rc_s0.fx";
		spec.inlineGraphics = true;
		spec.rootConstMask = 0xFu;
		spec.hasSamplerOverride = true;
		spec.samplerMode = Bunny::DX12CustomShaderSamplerMode::Null;
		spec.allWriteMask = 0x5u; // R | B only, without blend= -> BlendEnable must become TRUE
		spec.stencilEnable = true;
		spec.stencilReadMask = 0x3Cu;
		spec.stencilWriteMask = 0x5Au;
		spec.stencilFront = Bunny::DX12CustomShaderStencilFace{ .comparison = 2, .pass = 2, .depthFail = 0, .stencilFail = 0 }; // equal, replace, keep, keep
		spec.stencilBack = Bunny::DX12CustomShaderStencilFace{ .comparison = 3, .pass = 4, .depthFail = 3, .stencilFail = 1 };  // less_equal, decr_sat, incr_sat, zero

		// 1a. mask-alone enables BlendEnable in FillBlendDesc and MergeCallerDrawState
		D3D12_BLEND_DESC standaloneBlend{};
		Bunny::DX12CustomShaderPipelineAssembler::FillBlendDesc(spec, &standaloneBlend);
		H6Require(standaloneBlend.RenderTarget[0].BlendEnable == TRUE &&
			standaloneBlend.RenderTarget[0].RenderTargetWriteMask == 0x5u,
			"H6d FillBlendDesc mask alone enables BlendEnable and applies write mask");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC mergeDesc{};
		mergeDesc.NumRenderTargets = 1;
		mergeDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		mergeDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		H6Require(Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(spec, mergeDesc),
			"H6d MergeCallerDrawState succeeds for mask-alone spec");
		H6Require(mergeDesc.BlendState.RenderTarget[0].BlendEnable == TRUE &&
			mergeDesc.BlendState.RenderTarget[0].RenderTargetWriteMask == 0x5u,
			"H6d MergeCallerDrawState mask alone enables BlendEnable");

		// Verify blend=disable + mask keeps BlendEnable=FALSE
		Bunny::DX12CustomShaderElementSpec disabledSpec = spec;
		disabledSpec.hasBlend = true;
		disabledSpec.blendDisabled = true;
		disabledSpec.blendSlots.push_back(Bunny::DX12CustomShaderBlendSlot{});
		D3D12_BLEND_DESC disabledBlend{};
		Bunny::DX12CustomShaderPipelineAssembler::FillBlendDesc(disabledSpec, &disabledBlend);
		H6Require(disabledBlend.RenderTarget[0].BlendEnable == FALSE &&
			disabledBlend.RenderTarget[0].RenderTargetWriteMask == 0x5u,
			"H6d blend=disable + mask keeps BlendEnable=FALSE while setting write mask");

		// 1b. Standalone stencil fields applied accurately
		D3D12_DEPTH_STENCIL_DESC dsDesc{};
		Bunny::DX12CustomShaderPipelineAssembler::ApplyStandaloneDepthStencil(spec, DXGI_FORMAT_D24_UNORM_S8_UINT, dsDesc);
		H6Require(dsDesc.StencilEnable == TRUE &&
			dsDesc.StencilReadMask == 0x3Cu && dsDesc.StencilWriteMask == 0x5Au &&
			dsDesc.FrontFace.StencilPassOp == D3D12_STENCIL_OP_REPLACE &&
			dsDesc.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_EQUAL &&
			dsDesc.BackFace.StencilFailOp == D3D12_STENCIL_OP_ZERO &&
			dsDesc.BackFace.StencilFunc == D3D12_COMPARISON_FUNC_LESS_EQUAL,
			"H6d ApplyStandaloneDepthStencil wires read/write mask and front/back faces");

		// 1c. Standalone EnsurePipelineEx builds extended root signature WITH root constants
		//     AND safe s0 static sampler when shader declares s0 under sampler=null + .txt/.fx files!
		std::array<DXGI_FORMAT, 8> rtvFmts{};
		rtvFmts[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		const auto pipe = Bunny::DX12CustomShaderPipelineCache::EnsurePipelineEx(
			rawDevice, spec, 1, rtvFmts, DXGI_FORMAT_D24_UNORM_S8_UINT, false);
		H6Require(pipe.state != nullptr && pipe.rootSignature != nullptr && pipe.ownsRootSignature &&
			pipe.rootLayout.extended && pipe.rootLayout.hasRootConstants &&
			(pipe.rootLayout.declaredSamplerMask & 1u) != 0,
			"H6d EnsurePipelineEx built extended root sig with root constants, declared s0 under sampler=null, stencil, and .txt/.fx shaders");
		Bunny::DX12CustomShaderPipelineCache::TakePipelines(rawDevice);
	}

	// =========================================================================
	// Part 2: cache_shaders=0 still loads valid .bin, recursive_include (FXC + DXC),
	//         binary magic vs .txt/.fx detection, DXC compile flags
	// =========================================================================
	{
		const auto incDir = dir / "inc_test";
		std::filesystem::create_directories(incDir / "sub", ec);
		WriteUtf8TextFile(incDir / "hdr.hlsli", "#define H6D_PICK 1\n");
		WriteUtf8TextFile(incDir / "sub" / "hdr.hlsli", "#define H6D_PICK 2\n");
		WriteUtf8TextFile(incDir / "sub" / "nested.hlsli", "#include \"hdr.hlsli\"\n");
		const auto mainPath = incDir / "probe.txt";
		WriteUtf8TextFile(mainPath,
			"#include \"sub/nested.hlsli\"\n"
			"#if H6D_PICK == 2\n"
			"Texture2D<float4> t2 : register(t2);\n"
			"float4 main() : SV_Target { return t2.Load(int3(0,0,0)); }\n"
			"#else\n"
			"Texture2D<float4> t1 : register(t1);\n"
			"float4 main() : SV_Target { return t1.Load(int3(0,0,0)); }\n"
			"#endif\n");

		auto findTexSlot = [](const Bunny::DX12CustomShaderBytecode &bc) -> int {
			ComPtr<ID3D12ShaderReflection> refl;
			D3D12_SHADER_DESC sd{};
			if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bc.data, bc.size, &refl)) ||
				FAILED(refl->GetDesc(&sd)))
				return -1;
			for (UINT i = 0; i < sd.BoundResources; ++i) {
				D3D12_SHADER_INPUT_BIND_DESC b{};
				if (SUCCEEDED(refl->GetResourceBindingDesc(i, &b)) && b.Type == D3D_SIT_TEXTURE)
					return static_cast<int>(b.BindPoint);
			}
			return -1;
		};

		Bunny::DX12CustomShaderCompile::ClearCache();
		Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(false);
		std::wstring err;

		// recursive_include = 0 -> resolves "hdr.hlsli" from root incDir -> H6D_PICK == 1 -> t1
		Bunny::DX12CustomShaderCompile::SetIncludeMode(0);
		auto sm5Root = Bunny::DX12CustomShaderCompile::CompileStageWithModel(mainPath.native(), 4, 5, &err);
		auto sm6Root = Bunny::DX12CustomShaderCompile::CompileStage(mainPath.native(), 4, &err);
		H6Require(bool(sm5Root) && findTexSlot(sm5Root) == 1, "H6d FXC recursive_include=0 resolved root header (t1)");
		H6Require(bool(sm6Root) && findTexSlot(sm6Root) == 1, "H6d DXC recursive_include=0 resolved root header (t1)");

		// recursive_include = 1 -> resolves "hdr.hlsli" from sub/ -> H6D_PICK == 2 -> t2
		Bunny::DX12CustomShaderCompile::SetIncludeMode(1);
		auto sm5Rec = Bunny::DX12CustomShaderCompile::CompileStageWithModel(mainPath.native(), 4, 5, &err);
		auto sm6Rec = Bunny::DX12CustomShaderCompile::CompileStage(mainPath.native(), 4, &err);
		H6Require(bool(sm5Rec) && findTexSlot(sm5Rec) == 2, "H6d FXC recursive_include=1 resolved nested sub/ header (t2)");
		H6Require(bool(sm6Rec) && findTexSlot(sm6Rec) == 2, "H6d DXC recursive_include=1 resolved nested sub/ header (t2)");

		// Binary magic detection: write compiled SM6 bytecode to .cso and load through CompileStage
		const auto binPath = incDir / "precompiled.cso";
		{
			std::ofstream out(binPath, std::ios::binary);
			out.write(static_cast<const char *>(sm6Rec.data), static_cast<std::streamsize>(sm6Rec.size));
		}
		H6Require(!Bunny::DX12CustomShaderCompile::IsCompiledShaderBinaryFile(mainPath.native()),
			"H6d .txt HLSL is not detected as compiled binary");
		H6Require(Bunny::DX12CustomShaderCompile::IsCompiledShaderBinaryFile(binPath.native()),
			"H6d precompiled DXIL .cso is detected as compiled binary");
		auto loadedBin = Bunny::DX12CustomShaderCompile::CompileStage(binPath.native(), 4, &err);
		H6Require(bool(loadedBin) && loadedBin.size == sm6Rec.size &&
			std::memcmp(loadedBin.data, sm6Rec.data, sm6Rec.size) == 0,
			"H6d CompileStage passes precompiled binary straight through");

		// cache_shaders = 0 STILL loads an existing matching-timestamp .bin cache!
		const auto cacheSrc = incDir / "cached_probe.hlsl";
		WriteUtf8TextFile(cacheSrc, "float4 main() : SV_Target { return float4(0.2, 0.4, 0.6, 1.0); }\n");
		Bunny::DX12CustomShaderCompile::ClearCache();
		Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(true);
		auto compiledOrig = Bunny::DX12CustomShaderCompile::CompileStage(cacheSrc.native(), 4, &err);
		H6Require(bool(compiledOrig), "H6d initial compile with cache_shaders=1");
		const auto cacheBin = Bunny::DX12CustomShaderCompile::DiskCachePath(cacheSrc.native(), "ps_6_0");
		H6Require(std::filesystem::exists(cacheBin), "H6d .bin cache written when cache_shaders=1");

		WIN32_FILE_ATTRIBUTE_DATA origAttr{};
		H6Require(GetFileAttributesExW(cacheSrc.c_str(), GetFileExInfoStandard, &origAttr) != 0, "H6d stat cacheSrc");
		WriteUtf8TextFile(cacheSrc, "%%% BROKEN SYNTAX IF RECOMPILED %%%");
		{
			HANDLE fh = CreateFileW(cacheSrc.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			H6Require(fh != INVALID_HANDLE_VALUE && SetFileTime(fh, nullptr, nullptr, &origAttr.ftLastWriteTime) != 0,
				"H6d restore cacheSrc mtime");
			CloseHandle(fh);
		}
		Bunny::DX12CustomShaderCompile::ClearCache();
		Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(false); // cache_shaders = 0!
		auto loadedWithCacheDisabled = Bunny::DX12CustomShaderCompile::CompileStage(cacheSrc.native(), 4, &err);
		H6Require(bool(loadedWithCacheDisabled) && loadedWithCacheDisabled.size == compiledOrig.size,
			"H6d cache_shaders=0 still loads existing matching-timestamp .bin cache");

		// DXC compile flags test (debug + pack_matrix_row_major + ieee_strictness + warnings_are_errors + all_resources_bound)
		const auto flagsSrc = incDir / "flags_probe.hlsl";
		WriteUtf8TextFile(flagsSrc,
			"float4 main() : SV_Target {\n"
			"    float4x4 m = float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1);\n"
			"    return mul(float4(1,2,3,1), m);\n"
			"}\n");
		const uint32_t dxcFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_PACK_MATRIX_ROW_MAJOR |
			D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS |
			D3DCOMPILE_ALL_RESOURCES_BOUND | D3DCOMPILE_OPTIMIZATION_LEVEL2;
		auto flagsBc = Bunny::DX12CustomShaderCompile::CompileStage(flagsSrc.native(), 4, &err, dxcFlags);
		H6Require(bool(flagsBc), "H6d DXC compile with combined flags succeeded");
	}

	// =========================================================================
	// Part 3: Conflicting ShaderFixes warning, export_binary collision (_1.bin),
	//         export_hlsl = 3 honoring [ShaderOverride*] model=
	// =========================================================================
	{
		const auto fixDir = dir / "ShaderFixesConflict";
		std::filesystem::create_directories(fixDir, ec);
		WriteUtf8TextFile(fixDir / "0123456789abcdef-ps_replace.txt", "float4 main() : SV_Target { return 1; }\n");
		WriteUtf8TextFile(fixDir / "0123456789abcdef-ps.txt", "ps_5_0\nret\n");

		const auto iniPath = dir / "conflict_check.ini";
		{
			std::ofstream out(iniPath);
			out << "[Rendering]\n"
				<< "override_directory=" << fixDir.string() << "\n"
				<< "[ShaderOverrideModelTest]\n"
				<< "hash=1122334455667788\n"
				<< "model=ps_5_0\n";
		}
		std::wstring loadStatus;
		bool hasWarnings = false;
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), &loadStatus, &hasWarnings, nullptr, DX12ModLoadReason::UserReload),
			"H6d load conflict_check.ini");
		bool sawConflictWarning = false;
		for (const auto &w : gShaderFixIndex.conflictWarnings) {
			if (w.find(L"Conflicting ShaderFixes") != std::wstring::npos &&
				w.find(L"0123456789abcdef-ps") != std::wstring::npos) {
				sawConflictWarning = true;
				break;
			}
		}
		H6Require(hasWarnings && sawConflictWarning, "H6d ShaderFixes scan warned on conflicting _replace.txt + .txt");
		H6Require(DX12ModGetShaderOverrideModel(0x1122334455667788ULL) == "ps_5_0",
			"H6d DX12ModGetShaderOverrideModel returns configured model");

		// export_hlsl = 3 honoring overrideShaderModel (ps_4_0 -> recompiled as ps_5_0)
		auto ps40 = H6dCompileHlsl("float4 main() : SV_Target { return float4(0.1, 0.2, 0.3, 1.0); }\n", "main", "ps_4_0");
		DX12HlslDecompileOptions decOpts;
		decOpts.exportLevel = 3;
		decOpts.overrideShaderModel = "ps_5_0";
		decOpts.sourcePath = (dir / "export_model_replace.txt").wstring();
		decOpts.includeMode = 0;
		std::string decompiled;
		std::string diag;
		H6Require(DX12DecompileDxbcToHlsl(
			{ static_cast<const uint8_t *>(ps40->GetBufferPointer()), ps40->GetBufferSize() },
			decOpts, decompiled, nullptr, &diag),
			"H6d export_hlsl=3 decompile + recompile succeeded");
		const size_t recompiledPos = decompiled.find("Recompiled ASM");
		H6Require(recompiledPos != std::string::npos &&
			decompiled.find("ps_5_0", recompiledPos) != std::string::npos,
			"H6d export_hlsl=3 honored overrideShaderModel=ps_5_0 in Recompiled ASM");

		// export_binary hash-collision disambiguation (_1.bin)
		auto vsDummy = H6dCompileHlsl("float4 main(uint id : SV_VertexID) : SV_Position { return float4(0,0,0,1); }\n", "main", "vs_5_0");
		auto psCol = H6dCompileHlsl("float4 main() : SV_Target { return float4(0.9, 0.8, 0.7, 1.0); }\n", "main", "ps_5_0");
		const uint64_t psColHash = DX12ModHashShaderBytecode(psCol->GetBufferPointer(), psCol->GetBufferSize());
		const auto cacheDir = dir / "ShaderCacheCollision";
		std::filesystem::create_directories(cacheDir, ec);
		wchar_t baseName[64], collName[64], collName2[64];
		swprintf_s(baseName, L"%016llx-ps.bin", static_cast<unsigned long long>(psColHash));
		swprintf_s(collName, L"%016llx-ps_1.bin", static_cast<unsigned long long>(psColHash));
		swprintf_s(collName2, L"%016llx-ps_2.bin", static_cast<unsigned long long>(psColHash));
		const char fakePayload[] = "DXBC_FAKE_HASH_COLLISION_PAYLOAD_BYTES_1234567890";
		{
			std::ofstream pre(cacheDir / baseName, std::ios::binary);
			pre.write(fakePayload, sizeof(fakePayload));
		}
		DX12ShaderExportConfig expCfg{};
		expCfg.cacheDirectory = cacheDir.wstring();
		expCfg.exportBinary = true;
		DX12SetShaderExportConfig(expCfg);

		D3D12_ROOT_SIGNATURE_DESC emptyRs{};
		ComPtr<ID3DBlob> rsBlob;
		H6CheckHr(D3D12SerializeRootSignature(&emptyRs, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H6d serialize empty rs");
		ComPtr<ID3D12RootSignature> emptyRoot;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&emptyRoot)), "H6d create empty rs");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC colPsoDesc{};
		colPsoDesc.pRootSignature = emptyRoot.Get();
		colPsoDesc.VS = { vsDummy->GetBufferPointer(), vsDummy->GetBufferSize() };
		colPsoDesc.PS = { psCol->GetBufferPointer(), psCol->GetBufferSize() };
		colPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		colPsoDesc.SampleMask = UINT_MAX;
		colPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		colPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		colPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		colPsoDesc.NumRenderTargets = 1;
		colPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		colPsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> colPso;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&colPsoDesc, IID_PPV_ARGS(&colPso)), "H6d create collision PSO");
		H6Require(H6dFileHasBytes(cacheDir / baseName, fakePayload, sizeof(fakePayload)),
			"H6d export_binary preserved existing colliding .bin");
		H6Require(H6dFileHasBytes(cacheDir / collName, psCol->GetBufferPointer(), psCol->GetBufferSize()),
			"H6d export_binary wrote colliding shader to _1.bin");
		// Creating a second identical PSO must NOT create _2.bin
		ComPtr<ID3D12PipelineState> colPso2;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&colPsoDesc, IID_PPV_ARGS(&colPso2)), "H6d create duplicate PSO");
		H6Require(!std::filesystem::exists(cacheDir / collName2),
			"H6d export_binary did not duplicate identical bytecode into _2.bin");
		DX12SetShaderExportConfig(DX12ShaderExportConfig{});
	}

	// Shared 4x4 RGBA8_UNORM RT + D24S8 DSV + heaps for GPU tests (Parts 4, 5, 6)
	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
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
	H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex)), "H6d create RT");

	D3D12_RESOURCE_DESC dsvTexDesc = rtDesc;
	dsvTexDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	dsvTexDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> dsvTex;
	H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &dsvTexDesc,
		D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&dsvTex)), "H6d create DSV tex");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H6d create RTV heap");
	ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "H6d create DSV heap");
	ctx.wrappedDevice->CreateDepthStencilView(dsvTex.Get(), nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());

	const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_VIEWPORT vp4{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
	const D3D12_RECT sc4{ 0, 0, 4, 4 };

	// Create 2x1 Red/Blue texture for sampler filter verification (Part 4)
	D3D12_RESOURCE_DESC tex2x1Desc{};
	tex2x1Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	tex2x1Desc.Width = 2;
	tex2x1Desc.Height = 1;
	tex2x1Desc.DepthOrArraySize = 1;
	tex2x1Desc.MipLevels = 1;
	tex2x1Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	tex2x1Desc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> tex2x1;
	H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex2x1Desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex2x1)), "H6d create 2x1 tex");
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT texFp{};
	UINT texRows = 0;
	UINT64 texRowBytes = 0, texTotal = 0;
	ctx.wrappedDevice->GetCopyableFootprints(&tex2x1Desc, 0, 1, 0, &texFp, &texRows, &texRowBytes, &texTotal);
	D3D12_RESOURCE_DESC upDesc{};
	upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	upDesc.Width = (std::max)(UINT64{256}, texTotal);
	upDesc.Height = 1;
	upDesc.DepthOrArraySize = 1;
	upDesc.MipLevels = 1;
	upDesc.SampleDesc.Count = 1;
	upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> texUpload;
	H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&texUpload)), "H6d create 2x1 upload");
	{
		void *p = nullptr;
		H6CheckHr(texUpload->Map(0, nullptr, &p), "H6d map 2x1 upload");
		auto *dst = static_cast<uint8_t *>(p) + texFp.Offset;
		// Pixel (0,0) = Pure Red (255,0,0,255), Pixel (1,0) = Pure Blue (0,0,255,255)
		dst[0] = 255; dst[1] = 0; dst[2] = 0; dst[3] = 255;
		dst[4] = 0; dst[5] = 0; dst[6] = 255; dst[7] = 255;
		texUpload->Unmap(0, nullptr);

		ctx.Reset();
		D3D12_TEXTURE_COPY_LOCATION srcLoc{ texUpload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, { texFp } };
		D3D12_TEXTURE_COPY_LOCATION dstLoc{ tex2x1.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		ctx.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = { tex2x1.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE };
		ctx.list->ResourceBarrier(1, &b);
		ctx.ExecuteAndWait();
	}

	// =========================================================================
	// Part 4: Caller-graphics sampler override (static sampler + sampler table)
	//         AND GameShaderDraw scissor_enable = false
	// =========================================================================
	{
		auto vsFull = H6dCompileHlsl(
			"float4 main(uint id : SV_VertexID) : SV_Position {\n"
			"    return float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.0, 1.0);\n"
			"}\n", "main", "vs_5_0");
		// Sample at u = 0.45: nearest texel is (0,0)=Red(255,0,0); bilinear blends ~60% Red + 40% Blue -> B ~ 102!
		auto psSamp = H6dCompileHlsl(
			"Texture2D<float4> tex0 : register(t0);\n"
			"SamplerState samp0 : register(s0);\n"
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"    return tex0.Sample(samp0, float2(0.45, 0.5));\n"
			"}\n", "main", "ps_5_0");
		const uint64_t psSampHash = DX12ModHashShaderBytecode(psSamp->GetBufferPointer(), psSamp->GetBufferSize());

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H6d create SRV heap");
		ctx.wrappedDevice->CreateShaderResourceView(tex2x1.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());

		// 4a. Static linear sampler root sig -> CustomShader sampler = point_filter
		D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER staticParams[1]{};
		staticParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		staticParams[0].DescriptorTable = { 1, &srvRange };
		staticParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_STATIC_SAMPLER_DESC linearStatic{};
		linearStatic.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		linearStatic.AddressU = linearStatic.AddressV = linearStatic.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		linearStatic.MaxAnisotropy = 1;
		linearStatic.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		linearStatic.MaxLOD = D3D12_FLOAT32_MAX;
		linearStatic.ShaderRegister = 0;
		linearStatic.RegisterSpace = 0;
		linearStatic.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsStaticDesc{ 1, staticParams, 1, &linearStatic, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> rsStaticBlob;
		H6CheckHr(D3D12SerializeRootSignature(&rsStaticDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsStaticBlob, nullptr), "H6d ser static rs");
		ComPtr<ID3D12RootSignature> rsStatic;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsStaticBlob->GetBufferPointer(), rsStaticBlob->GetBufferSize(),
			IID_PPV_ARGS(&rsStatic)), "H6d create static rs");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoStaticDesc{};
		psoStaticDesc.pRootSignature = rsStatic.Get();
		psoStaticDesc.VS = { vsFull->GetBufferPointer(), vsFull->GetBufferSize() };
		psoStaticDesc.PS = { psSamp->GetBufferPointer(), psSamp->GetBufferSize() };
		psoStaticDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		psoStaticDesc.SampleMask = UINT_MAX;
		psoStaticDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		psoStaticDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoStaticDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoStaticDesc.NumRenderTargets = 1;
		psoStaticDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		psoStaticDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> psoStatic;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoStaticDesc, IID_PPV_ARGS(&psoStatic)), "H6d create static samp PSO");

		// 4b. Dynamic sampler descriptor-table root sig (Linear sampler in heap) -> CustomShader sampler = point_filter
		D3D12_DESCRIPTOR_RANGE sampRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER tableParams[2]{};
		tableParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		tableParams[0].DescriptorTable = { 1, &srvRange };
		tableParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		tableParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		tableParams[1].DescriptorTable = { 1, &sampRange };
		tableParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsTableDesc{ 2, tableParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> rsTableBlob;
		H6CheckHr(D3D12SerializeRootSignature(&rsTableDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsTableBlob, nullptr), "H6d ser table rs");
		ComPtr<ID3D12RootSignature> rsTable;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsTableBlob->GetBufferPointer(), rsTableBlob->GetBufferSize(),
			IID_PPV_ARGS(&rsTable)), "H6d create table rs");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoTableDesc = psoStaticDesc;
		psoTableDesc.pRootSignature = rsTable.Get();
		ComPtr<ID3D12PipelineState> psoTable;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoTableDesc, IID_PPV_ARGS(&psoTable)), "H6d create table samp PSO");

		D3D12_DESCRIPTOR_HEAP_DESC sampHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> sampHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&sampHeapDesc, IID_PPV_ARGS(&sampHeap)), "H6d create sampler heap");
		D3D12_SAMPLER_DESC linearDesc{};
		linearDesc.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		linearDesc.AddressU = linearDesc.AddressV = linearDesc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		linearDesc.MaxAnisotropy = 1;
		linearDesc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		linearDesc.MaxLOD = D3D12_FLOAT32_MAX;
		ctx.wrappedDevice->CreateSampler(&linearDesc, sampHeap->GetCPUDescriptorHandleForHeapStart());

		const auto sampIni = dir / "h6d_sampler_scissor.ini";
		{
			std::ofstream out(sampIni);
			out << "[Constants]\n"
				<< "global $mode = 0\n"
				<< "[CustomShaderPointCaller]\n"
				<< "sampler = point_filter\n"
				<< "draw = from_caller\n"
				<< "[CustomShaderNoScissor]\n"
				<< "scissor_enable = false\n"
				<< "draw = 3, 0\n"
				<< "[ShaderOverrideSamp]\n"
				<< "hash = " << std::hex << std::setw(16) << std::setfill('0') << psSampHash << std::dec << "\n"
				<< "if $mode == 1\n"
				<< "    run = CustomShaderPointCaller\n"
				<< "    handling = skip\n"
				<< "elif $mode == 2\n"
				<< "    run = CustomShaderNoScissor\n"
				<< "    handling = skip\n"
				<< "endif\n";
		}
		H6Require(DX12ModRuntimeLoad(sampIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6d load h6d_sampler_scissor.ini");
		DX12ModRefreshRuntimeStateAfterReload();

		const float clearBlack[4] = { 0, 0, 0, 1 };
		auto runStaticDraw = [&](double modeVal, D3D12_RECT scissor) -> std::array<uint8_t, 4> {
			MigotoCommandVmUtils::SetGlobal(L"$mode", modeVal);
			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtvHandle, clearBlack, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &scissor);
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
			ctx.list->SetDescriptorHeaps(1, heaps);
			ctx.list->SetGraphicsRootSignature(rsStatic.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetPipelineState(psoStatic.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			return H6dReadbackRgba8Pixel(ctx, rtTex.Get(), 3, 3);
		};
		auto runTableDraw = [&](double modeVal) -> std::array<uint8_t, 4> {
			MigotoCommandVmUtils::SetGlobal(L"$mode", modeVal);
			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
			ctx.list->ClearRenderTargetView(rtvHandle, clearBlack, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ID3D12DescriptorHeap *heaps[] = { srvHeap.Get(), sampHeap.Get() };
			ctx.list->SetDescriptorHeaps(2, heaps);
			ctx.list->SetGraphicsRootSignature(rsTable.Get());
			ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetGraphicsRootDescriptorTable(1, sampHeap->GetGPUDescriptorHandleForHeapStart());
			ctx.list->SetPipelineState(psoTable.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			return H6dReadbackRgba8Pixel(ctx, rtTex.Get(), 1, 1);
		};

		// 4a check: static sampler baseline (Linear -> B > 40) vs CustomShader point_filter (Point -> B == 0, R == 255)
		const auto staticBase = runStaticDraw(0.0, sc4);
		const auto staticPoint = runStaticDraw(1.0, sc4);
		const auto staticAfter = runStaticDraw(0.0, sc4);
		H6Require(staticBase[2] >= 40, "H6d static sampler baseline is Linear (B >= 40)");
		H6Require(staticPoint[0] == 255 && staticPoint[2] == 0, "H6d caller-graphics sampler=point_filter overrode static sampler");
		H6Require(staticAfter[2] >= 40, "H6d static sampler cleanly restored to Linear after CustomShader");

		// 4b check: dynamic sampler descriptor table baseline (Linear -> B >= 40) vs point_filter (Point -> B == 0, R == 255)
		const auto tableBase = runTableDraw(0.0);
		const auto tablePoint = runTableDraw(1.0);
		const auto tableAfter = runTableDraw(0.0);
		H6Require(tableBase[2] >= 40, "H6d sampler table baseline is Linear (B >= 40)");
		H6Require(tablePoint[0] == 255 && tablePoint[2] == 0, "H6d caller-graphics sampler=point_filter overrode sampler descriptor table");
		H6Require(tableAfter[2] >= 40, "H6d sampler table cleanly restored to Linear after CustomShader");

		// 4c check: GameShaderDraw scissor_enable=false draws pixel (3,3) despite tight scissor {0,0,1,1}
		const D3D12_RECT tightScissor{ 0, 0, 1, 1 };
		const auto clipped = runStaticDraw(0.0, tightScissor);
		const auto unclipped = runStaticDraw(2.0, tightScissor);
		H6Require(clipped[0] == 0 && clipped[2] == 0, "H6d tight scissor clips pixel (3,3) on baseline draw");
		H6Require(unclipped[0] >= 100 && unclipped[2] >= 40, "H6d GameShaderDraw scissor_enable=false disabled scissor clipping");
	}

	// =========================================================================
	// Part 5: IniParams injection when RootCoversSrvSlot is true (unbounded space-0 SRV table)
	// =========================================================================
	{
		auto vsIni = H6dCompileHlsl(
			"float4 main(uint id : SV_VertexID) : SV_Position {\n"
			"    return float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.0, 1.0);\n"
			"}\n", "main", "vs_5_0");
		auto psIniOrig = H6dCompileHlsl(
			"Texture2D<float4> srvs[] : register(t0, space0);\n"
			"float4 main(float4 pos : SV_Position) : SV_Target { return float4(0.05, 0.05, 0.05, 1.0); }\n",
			"main", "ps_5_1");
		const uint64_t psIniHash = DX12ModHashShaderBytecode(psIniOrig->GetBufferPointer(), psIniOrig->GetBufferSize());

		const auto fixDir = dir / "ShaderFixesUnboundedIni";
		std::filesystem::create_directories(fixDir, ec);
		wchar_t psFixName[64];
		swprintf_s(psFixName, L"%016llx-ps_replace.txt", static_cast<unsigned long long>(psIniHash));
		WriteUtf8TextFile(fixDir / psFixName,
			"Texture1D<float4> IniParams : register(t120);\n"
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"    return IniParams.Load(int2(0, 0));\n"
			"}\n");

		const auto iniPath = dir / "h6d_unbounded_iniparams.ini";
		{
			std::ofstream out(iniPath);
			out << "[Rendering]\n"
				<< "override_directory=" << fixDir.string() << "\n"
				<< "[ShaderOverrideUnboundedIni]\n"
				<< "hash=" << std::hex << std::setw(16) << std::setfill('0') << psIniHash << std::dec << "\n"
				<< "x = 0.25\n"
				<< "y = 0.5\n"
				<< "z = 0.75\n"
				<< "w = 1.0\n";
		}
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6d load h6d_unbounded_iniparams.ini");
		DX12ModRefreshRuntimeStateAfterReload();

		// Unbounded SRV table covering t0..UINT_MAX in space 0 (RootCoversSrvSlot(t120) == true!)
		D3D12_DESCRIPTOR_RANGE1 unboundedRange{};
		unboundedRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		unboundedRange.NumDescriptors = UINT_MAX;
		unboundedRange.BaseShaderRegister = 0;
		unboundedRange.RegisterSpace = 0;
		unboundedRange.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
		unboundedRange.OffsetInDescriptorsFromTableStart = 0;
		D3D12_ROOT_PARAMETER1 rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.DescriptorTable = { 1, &unboundedRange };
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
		rsDesc.Desc_1_1 = { 1, &rootParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		ComPtr<ID3DBlob> rsBlob;
		H6CheckHr(D3D12SerializeVersionedRootSignature(&rsDesc, &rsBlob, nullptr), "H6d ser unbounded rs");
		ComPtr<ID3D12RootSignature> rsUnbounded;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&rsUnbounded)), "H6d create unbounded rs");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = rsUnbounded.Get();
		psoDesc.VS = { vsIni->GetBufferPointer(), vsIni->GetBufferSize() };
		psoDesc.PS = { psIniOrig->GetBufferPointer(), psIniOrig->GetBufferSize() };
		psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		psoDesc.SampleMask = UINT_MAX;
		psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.NumRenderTargets = 1;
		psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		psoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> psoUnbounded;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoUnbounded)), "H6d create unbounded PSO");

		// Small 4-descriptor game heap (smaller than slot 120!)
		D3D12_DESCRIPTOR_HEAP_DESC smallHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> smallHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&smallHeapDesc, IID_PPV_ARGS(&smallHeap)), "H6d create small SRV heap");
		ctx.wrappedDevice->CreateShaderResourceView(tex2x1.Get(), nullptr, smallHeap->GetCPUDescriptorHandleForHeapStart());

		const float clearBlack[4] = { 0, 0, 0, 1 };
		ctx.Reset();
		ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
		ctx.list->ClearRenderTargetView(rtvHandle, clearBlack, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp4);
		ctx.list->RSSetScissorRects(1, &sc4);
		ID3D12DescriptorHeap *heaps[] = { smallHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(rsUnbounded.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, smallHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(psoUnbounded.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.ExecuteAndWait();

		const auto px = H6dReadbackRgba8Pixel(ctx, rtTex.Get(), 1, 1);
		H6Require(px[0] >= 60 && px[0] <= 68 &&
			px[1] >= 124 && px[1] <= 132 &&
			px[2] >= 187 && px[2] <= 195 && px[3] == 255,
			"H6d IniParams injected cleanly into unbounded space-0 SRV table at t120");
	}

	// =========================================================================
	// Part 6: [ShaderOverride*] depth_filter per-stage revert & callerPipeline
	// =========================================================================
	{
		// Original VS: COLOR0 = Green (0, 1, 0, 1); Fixed VS: COLOR0 = Red (1, 0, 0, 1)
		auto vsOrig = H6dCompileHlsl(
			"struct VOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
			"VOut main(uint id : SV_VertexID) {\n"
			"    VOut o;\n"
			"    o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.5, 1.0);\n"
			"    o.col = float4(0.0, 1.0, 0.0, 1.0);\n"
			"    return o;\n"
			"}\n", "main", "vs_5_0");
		// Original PS: preserves VS RG, B=0; Fixed PS: preserves VS RG, B=1
		auto psOrig = H6dCompileHlsl(
			"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target {\n"
			"    return float4(col.r, col.g, 0.0, 1.0);\n"
			"}\n", "main", "ps_5_0");
		const uint64_t vsHash = DX12ModHashShaderBytecode(vsOrig->GetBufferPointer(), vsOrig->GetBufferSize());
		const uint64_t psHash = DX12ModHashShaderBytecode(psOrig->GetBufferPointer(), psOrig->GetBufferSize());

		const auto fixDir = dir / "ShaderFixesDepthFilter";
		std::filesystem::create_directories(fixDir, ec);
		wchar_t vsFixName[64], psFixName[64];
		swprintf_s(vsFixName, L"%016llx-vs_replace.txt", static_cast<unsigned long long>(vsHash));
		swprintf_s(psFixName, L"%016llx-ps_replace.txt", static_cast<unsigned long long>(psHash));
		WriteUtf8TextFile(fixDir / vsFixName,
			"struct VOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
			"VOut main(uint id : SV_VertexID) {\n"
			"    VOut o;\n"
			"    o.pos = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0, 0.5, 1.0);\n"
			"    o.col = float4(1.0, 0.0, 0.0, 1.0);\n"
			"    return o;\n"
			"}\n");
		WriteUtf8TextFile(fixDir / psFixName,
			"float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target {\n"
			"    return float4(col.r, col.g, 1.0, 1.0);\n"
			"}\n");

		const auto dfIni = dir / "h6d_depth_filter.ini";
		{
			std::ofstream out(dfIni);
			out << "[Rendering]\n"
				<< "override_directory=" << fixDir.string() << "\n"
				<< "[Constants]\n"
				<< "global $use_alt_rt = 0\n"
				<< "[ResourceAltRt]\n"
				<< "type = Texture2D\n"
				<< "width = 4\n"
				<< "height = 4\n"
				<< "format = R8G8B8A8_UNORM\n"
				<< "bind_flags = render_target shader_resource\n"
				<< "[ShaderOverrideDepthPs]\n"
				<< "hash=" << std::hex << std::setw(16) << std::setfill('0') << psHash << std::dec << "\n"
				<< "depth_filter = depth_active\n"
				<< "if $use_alt_rt == 1\n"
				<< "    o0 = ResourceAltRt\n"
				<< "endif\n";
		}
		H6Require(DX12ModRuntimeLoad(dfIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6d load h6d_depth_filter.ini");
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_ROOT_SIGNATURE_DESC emptyRs{};
		ComPtr<ID3DBlob> rsBlob;
		H6CheckHr(D3D12SerializeRootSignature(&emptyRs, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, nullptr), "H6d ser df rs");
		ComPtr<ID3D12RootSignature> dfRoot;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&dfRoot)), "H6d create df rs");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC dfPsoDesc{};
		dfPsoDesc.pRootSignature = dfRoot.Get();
		dfPsoDesc.VS = { vsOrig->GetBufferPointer(), vsOrig->GetBufferSize() };
		dfPsoDesc.PS = { psOrig->GetBufferPointer(), psOrig->GetBufferSize() };
		dfPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		dfPsoDesc.SampleMask = UINT_MAX;
		dfPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		dfPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		dfPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		dfPsoDesc.NumRenderTargets = 1;
		dfPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		dfPsoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
		dfPsoDesc.DepthStencilState.DepthEnable = FALSE;
		dfPsoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> dfPso;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&dfPsoDesc, IID_PPV_ARGS(&dfPso)), "H6d create df PSO");

		auto runDepthDraw = [&](bool bindDsv, double useAltRt, const float clearColor[4]) -> std::array<uint8_t, 4> {
			MigotoCommandVmUtils::SetGlobal(L"$use_alt_rt", useAltRt);
			ctx.Reset();
			ctx.list->OMSetRenderTargets(1, &rtvHandle, FALSE, bindDsv ? &dsvHandle : nullptr);
			ctx.list->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
			ctx.list->RSSetViewports(1, &vp4);
			ctx.list->RSSetScissorRects(1, &sc4);
			ctx.list->SetGraphicsRootSignature(dfRoot.Get());
			ctx.list->SetPipelineState(dfPso.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.ExecuteAndWait();
			return H6dReadbackRgba8Pixel(ctx, rtTex.Get(), 1, 1);
		};

		const float clearZero[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

		// 6a. DSV bound -> depth_active matches -> Fixed VS (R=255) + Fixed PS (B=255)
		const auto pxActive = runDepthDraw(true, 0.0, clearZero);
		H6Require(pxActive[0] == 255 && pxActive[1] == 0 && pxActive[2] == 255,
			"H6d depth_filter=depth_active with DSV keeps both Fixed VS and Fixed PS");

		// 6b. NO DSV -> depth_active fails ONLY for PS -> Fixed VS (R=255) + Reverted Original PS (B=0)!
		const auto pxInactive = runDepthDraw(false, 0.0, clearZero);
		H6Require(pxInactive[0] == 255 && pxInactive[1] == 0 && pxInactive[2] == 0,
			"H6d depth_filter per-stage revert reverts ONLY PS while keeping Fixed VS active");

		// 6c. NO DSV + o0 = ResourceAltRt (forces originalDraw.callerPipeline!) ->
		//     ResourceAltRt receives Fixed VS (R=255) + Reverted Original PS (B=0), while original RT stays cleared!
		const auto pxMainUntouched = runDepthDraw(false, 1.0, clearZero);
		H6Require(pxMainUntouched[0] == 0 && pxMainUntouched[1] == 0 && pxMainUntouched[2] == 0,
			"H6d o0=ResourceAltRt redirected draw away from main RT");
		std::shared_ptr<const DX12TextureView> altView;
		H6Require(DX12DrawTextureCaptureUtils::ReadNamedView(ctx.wrappedDevice.Get(), nullptr, nullptr,
			L"ResourceAltRt", altView) == DX12NamedTextureResult::Resolved && altView && altView->resource,
			"H6d ResourceAltRt created");
		const auto pxAlt = H6dReadbackRgba8Pixel(ctx, altView->resource.Get(), 1, 1, DX12ModTextureReadState);
		H6Require(pxAlt[0] == 255 && pxAlt[1] == 0 && pxAlt[2] == 0,
			"H6d depth_filter still reverts PS when callerPipeline output override is active");
	}

	// Restore globals & clean up mod state before tearing down device
	Bunny::DX12CustomShaderCompile::SetDiskCacheEnabled(savedDiskCache);
	Bunny::DX12CustomShaderCompile::SetIncludeMode(savedIncludeMode);
	Bunny::DX12CustomShaderCompile::ClearCache();
	DX12SetShaderExportConfig(savedExportCfg);
	{
		const auto emptyIni = dir / "empty_h6d.ini";
		WriteUtf8TextFile(emptyIni, "[Constants]\n");
		DX12ModRuntimeLoad(emptyIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
		DX12ModRefreshRuntimeStateAfterReload();
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6d zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6d Shaders, CustomShader, Sampler, DepthFilter, Compilation & Export Parity");
}

// ============================================================================
// Batch H6e: [Device], [Loader], [Logging], [System], INI Validation & Safety
// ============================================================================
void TestH6eDeviceLoaderIniParity(IDXGIFactory4 *factory, ID3D12Device *rawDevice)
{
	H6Require(factory != nullptr && rawDevice != nullptr, "H6e factory and WARP device available");
	H6GpuContext ctx(rawDevice);

	const auto dir = std::filesystem::temp_directory_path() /
		("dx12_h6e_parity_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);

	// =========================================================================
	// Part 1: [Loader] dynamic >1024 targets, targets > target precedence,
	//         forward-slash normalization, rundll32 command-line validation,
	//         and loader-lock-safe native_passthrough check
	// =========================================================================
	{
		// 1a. Dynamic targets list > 1024 characters + targets overrides legacy target
		const auto longTargetsIni = dir / "h6e_long_targets.ini";
		std::string longList;
		for (int i = 0; i < 60; ++i)
			longList += "FillerGameNumber" + std::to_string(i) + "_LongExecutableName.exe | ";
		longList += "SubDir/FinalTargetGame.exe";
		H6Require(longList.size() > 1400, "H6e constructed targets list exceeding 1024 chars");
		WriteUtf8TextFile(longTargetsIni,
			"[Loader]\n"
			"loader = 3DMigoto Loader.exe\n"
			"target = LegacyOnlyTarget.exe\n"
			"targets = " + longList + "\n"
			"[System]\n"
			"native_passthrough = true\n");

		const auto dFinal = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll",
			L"D:\\Games\\SubDir\\FinalTargetGame.exe",
			longTargetsIni.c_str());
		H6Require(dFinal.allowed && dFinal.role == D3D12ProcessGateRoleTargetRuntime,
			"H6e dynamic >1024-char targets list and forward-slash target both match");

		const auto dLegacy = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll",
			L"D:\\Games\\LegacyOnlyTarget.exe",
			longTargetsIni.c_str());
		H6Require(!dLegacy.allowed && dLegacy.role == D3D12ProcessGateRoleReject,
			"H6e non-empty [Loader] targets takes precedence over legacy target");

		H6Require(D3D12ProcessGateUtils::ReadNativePassthroughLite(longTargetsIni.c_str()),
			"H6e loader-lock-safe ReadNativePassthroughLite detects native_passthrough = true");

		// 1b. Forward-slash normalization on single target & check_target_even_without_loader
		const auto slashIni = dir / "h6e_slash_target.ini";
		WriteUtf8TextFile(slashIni,
			"[Loader]\n"
			"target = Bin/Win64/Game.exe\n"
			"check_target_even_without_loader = 1\n"
			"[System]\n"
			"native_passthrough = 0\n");

		const auto dSlashOk = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll",
			L"C:\\Game\\Bin\\Win64\\Game.exe",
			slashIni.c_str());
		H6Require(dSlashOk.allowed && dSlashOk.role == D3D12ProcessGateRoleTargetRuntime,
			"H6e forward-slash target normalizes to backslash and matches");

		const auto dSlashReject = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Game\\d3d12.dll",
			L"C:\\Game\\OtherLauncher.exe",
			slashIni.c_str());
		H6Require(!dSlashReject.allowed && dSlashReject.role == D3D12ProcessGateRoleReject,
			"H6e check_target_even_without_loader=1 rejects non-matching same-dir process");
		H6Require(!D3D12ProcessGateUtils::ReadNativePassthroughLite(slashIni.c_str()),
			"H6e ReadNativePassthroughLite returns false when native_passthrough = 0");

		// 1c. rundll32.exe command-line validation
		const auto dRundllUnrelated = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll",
			L"C:\\Windows\\System32\\rundll32.exe",
			longTargetsIni.c_str(),
			L"rundll32.exe shell32.dll,Control_RunDLL");
		H6Require(!dRundllUnrelated.allowed && dRundllUnrelated.role == D3D12ProcessGateRoleReject,
			"H6e unrelated rundll32.exe command line is rejected");

		const auto dRundllProfile = D3D12ProcessGateUtils::EvaluateForPaths(
			L"C:\\Injector\\d3d12.dll",
			L"C:\\Windows\\System32\\rundll32.exe",
			longTargetsIni.c_str(),
			L"\"C:\\Windows\\System32\\rundll32.exe\" \"C:\\Injector\\d3d12.dll\",Install3DMigotoDriverProfile MyGame");
		H6Require(dRundllProfile.allowed && dRundllProfile.role == D3D12ProcessGateRoleBootstrapOnly,
			"H6e profile-helper rundll32.exe command line is allowed as BootstrapOnly");
	}

	// =========================================================================
	// Part 2: [System] proxy_d3d12 SearchPathW bare-name fallback + self-block
	// =========================================================================
	{
		const auto proxyIni = dir / "h6e_proxy_bare.ini";
		WriteUtf8TextFile(proxyIni,
			"[System]\n"
			"proxy_d3d12 = kernel32.dll\n");
		const std::wstring fakeSelf = (dir / "d3d12.dll").wstring();

		std::wstring resolved;
		bool usedCustom = false;
		bool blockedSelf = false;
		H6Require(D3D12ProxyRuntime::ResolveTargetPath(
			fakeSelf.c_str(), proxyIni.c_str(), &resolved, &usedCustom, &blockedSelf),
			"H6e ResolveTargetPath succeeds for bare DLL name");
		H6Require(usedCustom && !blockedSelf,
			"H6e bare DLL name resolves via SearchPathW when absent from module dir");
		H6Require(Bunny::IniDocumentText::ToLower(resolved).ends_with(L"\\kernel32.dll"),
			"H6e SearchPathW resolved full path to kernel32.dll");

		// Self-load guard still blocks when SearchPathW resolves to our own canonical path
		std::wstring selfResolved;
		bool selfCustom = false;
		bool selfBlocked = false;
		H6Require(D3D12ProxyRuntime::ResolveTargetPath(
			resolved.c_str(), proxyIni.c_str(), &selfResolved, &selfCustom, &selfBlocked),
			"H6e ResolveTargetPath falls back safely when bare name resolves to self");
		H6Require(!selfCustom && selfBlocked,
			"H6e SearchPathW bare-name self-recursion blocked and fell back to System32\\d3d12.dll");
	}

	// =========================================================================
	// Part 3: [Device] NeedsOutputModeHook adapter wrap, upscale_mode=1 index
	//         sync + DXGI_PRESENT_TEST guard, DefWindowProcA ANSI hook,
	//         and upscaling_switch_bb scan in [ShaderRegex*] / [Key*]
	// =========================================================================
	{
		// 3a. Adapter wrapping activates on refresh_rate alone (without filter_refresh_rate)
		DX12DeviceConfig::Reset();
		DX12DeviceSettings refreshOnly{};
		refreshOnly.refreshRate = 60;
		DX12DeviceConfig::Apply(refreshOnly);
		H6Require(!DX12DeviceConfig::HasFilterRefreshRates() && DX12DeviceConfig::NeedsOutputModeHook(),
			"H6e refresh_rate alone triggers NeedsOutputModeHook");

		ComPtr<IDXGIFactory4> rawFactory = factory;
		void *wfPtr = rawFactory.Detach();
		H6Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &wfPtr),
			"H6e wrap factory for adapter output-mode hook");
		ComPtr<IDXGIFactory4> wf;
		wf.Attach(static_cast<IDXGIFactory4 *>(wfPtr));

		ComPtr<IDXGIAdapter1> adapter1;
		if (SUCCEEDED(wf->EnumAdapters1(0, &adapter1)) && adapter1) {
			H6Require(DX12Wrapper::Unwrap(adapter1.Get()) != adapter1.Get(),
				"H6e EnumAdapters1 wraps adapter when refresh_rate is set without filter_refresh_rate");
		}
		adapter1.Reset();

		// 3b. upscale_mode = 1 backbuffer index sync + DXGI_PRESENT_TEST guard + AcquireCurrentBackBuffer(Fake)
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"DX12H6eUpscaleSyncWnd";
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"H6e", WS_POPUP, 0, 0, 128, 128,
			nullptr, nullptr, wc.hInstance, nullptr);
		H6Require(hwnd != nullptr, "H6e test HWND created");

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
		H6CheckHr(wf->CreateSwapChainForHwnd(ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"H6e CreateSwapChainForHwnd with upscale_mode=1 (3 buffers)");
		ComPtr<IDXGISwapChain3> sc3;
		H6CheckHr(sc1.As(&sc3), "H6e QI IDXGISwapChain3");
		IDXGISwapChain *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc3.Get()));
		H6Require(DX12DeviceConfig::IsFakeSwapChainActive(nativeSc), "H6e secondary swapchain active");
		DX12RuntimeState::SetActiveSwapChain(nativeSc);

		const UINT idxBeforeTest = sc3->GetCurrentBackBufferIndex();
		H6CheckHr(sc3->Present(0, DXGI_PRESENT_TEST), "H6e Present(DXGI_PRESENT_TEST)");
		const UINT idxAfterTest = sc3->GetCurrentBackBufferIndex();
		H6Require(idxAfterTest == idxBeforeTest,
			"H6e DXGI_PRESENT_TEST does not advance fake swapchain backbuffer index");

		H6CheckHr(sc3->Present(0, 0), "H6e real Present advances fake swapchain");
		ctx.WaitIdle();
		const UINT idxAfterReal = sc3->GetCurrentBackBufferIndex();
		H6Require(DX12DeviceConfig::GetFakeBackBufferIndex(nativeSc, 99) == idxAfterReal,
			"H6e DX12DeviceConfig tracks current fake backbuffer index after Present");

		ComPtr<ID3D12Resource> wrappedFakeBuf;
		H6CheckHr(sc3->GetBuffer(idxAfterReal, IID_PPV_ARGS(&wrappedFakeBuf)), "H6e GetBuffer(idxAfterReal)");
		ID3D12Resource *nativeFromGetBuffer = reinterpret_cast<ID3D12Resource *>(DX12Wrapper::Unwrap(wrappedFakeBuf.Get()));
		ComPtr<ID3D12Resource> acquiredFakeBuf;
		H6Require(DX12RuntimeState::AcquireCurrentBackBuffer(&acquiredFakeBuf, DX12BackBufferSelect::Fake),
			"H6e AcquireCurrentBackBuffer(Fake) succeeds");
		H6Require(acquiredFakeBuf.Get() == nativeFromGetBuffer,
			"H6e AcquireCurrentBackBuffer(Fake) returns exact fake backbuffer matching GetCurrentBackBufferIndex()");

		acquiredFakeBuf.Reset();
		wrappedFakeBuf.Reset();
		DX12RuntimeState::SetActiveSwapChain(nullptr);
		ctx.WaitIdle();
		sc3.Reset();
		sc1.Reset();
		wf.Reset();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
		DX12DeviceConfig::Reset();

		// 3c. DefWindowProcA ANSI hook tracks ANSI class cursor cleanly
		WNDCLASSEXA wcA{};
		wcA.cbSize = sizeof(wcA);
		wcA.lpfnWndProc = DefWindowProcA;
		wcA.hInstance = GetModuleHandleA(nullptr);
		wcA.hCursor = LoadCursorA(nullptr, MAKEINTRESOURCEA(32515)); // IDC_CROSS
		wcA.lpszClassName = "DX12H6eAnsiCursorWnd";
		RegisterClassExA(&wcA);
		HWND hwndA = CreateWindowExA(0, wcA.lpszClassName, "H6eAnsi", WS_POPUP, 0, 0, 64, 64,
			nullptr, nullptr, wcA.hInstance, nullptr);
		H6Require(hwndA != nullptr, "H6e ANSI test HWND created");

		DX12DeviceWindowHooks::InstallMouseHooksIfNeeded(false);
		DefWindowProcA(hwndA, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwndA), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		H6Require(DX12DeviceWindowHooks::TrackedCursor() == wcA.hCursor,
			"H6e DefWindowProcA WM_SETCURSOR tracks ANSI class cursor via GetClassLongPtrA");
		DX12DeviceWindowHooks::Shutdown();
		DestroyWindow(hwndA);
		UnregisterClassA(wcA.lpszClassName, wcA.hInstance);

		// 3d. special = upscaling_switch_bb detection inside [ShaderRegex*] and [Key*]
		const auto regexFlipIni = dir / "h6e_regex_flip.ini";
		WriteUtf8TextFile(regexFlipIni,
			"[Device]\n"
			"upscaling = 1\n"
			"[ShaderRegexFlip]\n"
			"shader_model = ps_5_0\n"
			"special = upscaling_switch_bb\n"
			"[ShaderRegexFlip.Pattern]\n"
			"dcl_temps 1\n");
		H6Require(DX12ModRuntimeLoad(regexFlipIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6e load regex upscaling_switch_bb INI");
		H6Require(DX12DeviceConfig::ExplicitBbFlipUsed(),
			"H6e detects special = upscaling_switch_bb inside [ShaderRegex*]");

		const auto keyFlipIni = dir / "h6e_key_flip.ini";
		WriteUtf8TextFile(keyFlipIni,
			"[Device]\n"
			"upscaling = 1\n"
			"[KeyFlip]\n"
			"key = F9\n"
			"type = toggle\n"
			"run = CommandListKeyFlip\n"
			"[CommandListKeyFlip]\n"
			"special = upscaling_switch_bb\n");
		H6Require(DX12ModRuntimeLoad(keyFlipIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"H6e load key upscaling_switch_bb INI");
		H6Require(DX12DeviceConfig::ExplicitBbFlipUsed(),
			"H6e detects special = upscaling_switch_bb via [Key*] command list");
		DX12DeviceConfig::Reset();
	}

	// =========================================================================
	// Part 4: [Logging] & [System] merged INI + expressions + root-first-wins
	//         + calls=0 override + legacy [Logging] crash = 1 / 2
	// =========================================================================
	{
		// 4a. Root calls = 0 resolves to DISABLED even in TIMING builds
		Bunny::IniDocument callsOffDoc;
		H6Require(callsOffDoc.Parse(L"[Logging]\ncalls = 0\n"), "H6e parse calls=0 doc");
		H6Require(DX12Runtime::ResolveVerbosityFromDocument(callsOffDoc) == migoto::LogVerbosity::DISABLED,
			"H6e explicit [Logging] calls = 0 resolves to DISABLED");

		// 4b. Included file overrides [Logging] calls via static expression; root-first-wins for [System] & [Rendering]
		const auto incOverrideIni = dir / "h6e_override_inc.ini";
		const auto rootMergeIni = dir / "h6e_root_merge.ini";
		WriteUtf8TextFile(incOverrideIni,
			"[Logging]\n"
			"calls = 1 && 1\n"
			"[System]\n"
			"mcp_enabled = 1\n");
		WriteUtf8TextFile(rootMergeIni,
			"[Include]\n"
			"include = h6e_override_inc.ini\n"
			"[Logging]\n"
			"calls = 0\n"
			"[System]\n"
			"mcp_enabled = 0\n"
			"mcp_enabled = 1\n"
			"[Rendering]\n"
			"cache_shaders = 1\n"
			"cache_shaders = 0\n");

		// First test root-only precedence (without include override)
		Bunny::IniDocument rootOnlyDoc;
		H6Require(rootOnlyDoc.Parse(
			L"[System]\nmcp_enabled = 0\nmcp_enabled = 1\n"
			L"[Rendering]\ncache_shaders = 1\ncache_shaders = 0\n"),
			"H6e parse root-only precedence doc");
		bool mcpVal = true;
		bool cacheVal = false;
		H6Require(rootOnlyDoc.GetGlobalBool(L"System", L"mcp_enabled", &mcpVal) && !mcpVal,
			"H6e [System] mcp_enabled uses root first-wins precedence");
		H6Require(rootOnlyDoc.GetGlobalBool(L"Rendering", L"cache_shaders", &cacheVal) && cacheVal,
			"H6e [Rendering] cache_shaders uses root first-wins precedence");

		// Now test merged INI where include overrides root [Logging] calls & [System] mcp_enabled
		Bunny::MigotoIniLoadResult merged;
		H6Require(Bunny::MigotoIniLoader::LoadWithIncludes(rootMergeIni.c_str(), &merged),
			"H6e LoadWithIncludes merged config");
		H6Require(DX12Runtime::ResolveVerbosityFromDocument(merged.document) == migoto::LogVerbosity::INFO,
			"H6e merged INI include overrides [Logging] calls using static expression");
		H6Require(merged.document.GetGlobalBool(L"System", L"mcp_enabled", &mcpVal) && mcpVal,
			"H6e included file overrides root [System] mcp_enabled");

		// 4c. Legacy [Logging] crash = 2 activates legacy handler and suppresses silent CrashDumps mode
		DX12CrashReportResetLegacyForTests();
		DX12CrashReportInstallLegacy(2);
		H6Require(DX12CrashReportLegacyLevel() == 2, "H6e DX12CrashReportInstallLegacy(2) activates level 2");
		DX12CrashReportInstall();
		H6Require(!DX12CrashReportIsInstalled(),
			"H6e legacy crash handler suppresses silent CrashDumps handler");
		DX12CrashReportResetLegacyForTests();
		H6Require(DX12CrashReportLegacyLevel() == 0, "H6e legacy crash handler resets cleanly");
	}

	// =========================================================================
	// Part 5: INI structural validation warnings (DX11 IniHandler parity)
	// =========================================================================
	{
		const auto incA = dir / "h6e_inc_a.ini";
		const auto incB = dir / "h6e_inc_b.ini";
		WriteUtf8TextFile(incA, "[Constants]\nglobal $inc_a = 1\n");
		WriteUtf8TextFile(incB, "[Constants]\nglobal $inc_b = 2\n");

		const auto validationIni = dir / "h6e_validation.ini";
		WriteUtf8TextFile(validationIni,
			"stray_preamble_key = 123\n"
			"[]\n"
			"ignored_inside_empty = 1\n"
			"[TotallyUnknownSection]\n"
			"foo = bar\n"
			"[Include]\n"
			"include = h6e_inc_a.ini\n"
			"include = h6e_inc_b.ini\n"
			"[ResourceDup]\n"
			"type = Texture2D\n"
			"width = 16\n"
			"height = 16\n"
			"format = R8G8B8A8_UNORM\n"
			"byte_width =\n"
			"[ResourceDup]\n"
			"type = Texture2D\n"
			"width = 999\n"
			"[ResourceEmptyMatch]\n"
			"original_dhash = 0123456789abcdef\n"
			"match_dhash =\n"
			"[Device]\n"
			"width = 1280\n"
			"width = 1920\n"
			"malformed_without_equals\n"
			"[KeyMulti]\n"
			"key = F1\n"
			"key = F2\n"
			"type = toggle\n"
			"[CommandListFlow]\n"
			"if $inc_a == 1\n"
			"    $inc_a = 2\n"
			"endif\n"
			"[ShaderRegexValid]\n"
			"shader_model = ps_5_0\n"
			"[ShaderRegexValid.Pattern]\n"
			"dcl_temps 1\n");

		Bunny::MigotoIniLoadResult res;
		H6Require(Bunny::MigotoIniLoader::LoadWithIncludes(validationIni.c_str(), &res),
			"H6e LoadWithIncludes succeeds despite stray preamble and structural warnings");
		H6Require(res.errors.empty(), "H6e structural issues produce warnings, not fatal errors");

		bool sawPreambleWarn = false;
		bool sawEmptyHeaderWarn = false;
		bool sawUnknownSectionWarn = false;
		bool sawDupSectionWarn = false;
		bool sawEmptyValueWarn = false;
		bool sawDupKeyDeviceWarn = false;
		bool sawMalformedDeviceWarn = false;
		bool sawFalseDupKeyMulti = false;
		bool sawFalseDupInclude = false;
		bool sawFalseMalformedFlow = false;

		for (const auto &w : res.warnings) {
			if (w.find(L"Entry outside of section") != std::wstring::npos) sawPreambleWarn = true;
			if (w.find(L"Empty section header") != std::wstring::npos) sawEmptyHeaderWarn = true;
			if (w.find(L"Unknown section type") != std::wstring::npos &&
				w.find(L"TotallyUnknownSection") != std::wstring::npos) sawUnknownSectionWarn = true;
			if (w.find(L"duplicate [ResourceDup]") != std::wstring::npos) sawDupSectionWarn = true;
			if (w.find(L"No value found for") != std::wstring::npos) sawEmptyValueWarn = true;
			if (w.find(L"Duplicate key found") != std::wstring::npos &&
				w.find(L"[Device]") != std::wstring::npos) sawDupKeyDeviceWarn = true;
			if (w.find(L"Malformed line") != std::wstring::npos &&
				w.find(L"[Device]") != std::wstring::npos) sawMalformedDeviceWarn = true;
			if (w.find(L"Duplicate key found") != std::wstring::npos &&
				w.find(L"KeyMulti") != std::wstring::npos) sawFalseDupKeyMulti = true;
			if (w.find(L"Duplicate key found") != std::wstring::npos &&
				w.find(L"[Include]") != std::wstring::npos) sawFalseDupInclude = true;
			if (w.find(L"Malformed line") != std::wstring::npos &&
				(w.find(L"CommandListFlow") != std::wstring::npos ||
				 w.find(L"ShaderRegexValid") != std::wstring::npos)) sawFalseMalformedFlow = true;
		}

		H6Require(sawPreambleWarn, "H6e warns on stray preamble line and continues parsing");
		H6Require(sawEmptyHeaderWarn, "H6e warns on empty [] section header");
		H6Require(sawUnknownSectionWarn, "H6e warns on unknown section header");
		H6Require(sawDupSectionWarn, "H6e warns on duplicate non-global [ResourceDup] section");
		H6Require(sawEmptyValueWarn, "H6e warns on empty value (key =)");
		H6Require(sawDupKeyDeviceWarn, "H6e warns on duplicate key in regular [Device] section");
		H6Require(sawMalformedDeviceWarn, "H6e warns on malformed line without '=' in [Device]");
		H6Require(!sawFalseDupKeyMulti, "H6e whitelists duplicate 'key' in [Key*]");
		H6Require(!sawFalseDupInclude, "H6e whitelists duplicate 'include' in [Include]");
		H6Require(!sawFalseMalformedFlow, "H6e allows lines without '=' in CommandList and ShaderRegex.Pattern");

		// Verify duplicate [ResourceDup] kept FIRST definition (width = 16, not 999)
		const auto *dupSec = res.document.FindSection(L"ResourceDup");
		H6Require(dupSec != nullptr, "H6e ResourceDup section present");
		const auto *widthEntry = dupSec->FindFirstSetting(L"width");
		H6Require(widthEntry != nullptr && widthEntry->value == L"16",
			"H6e duplicate [ResourceDup] preserves first definition and skips second body");

		// Verify [Device] width kept first value (1280) via FindGlobalSetting
		const auto devSettings = Bunny::ParseDeviceSettings(res.document);
		H6Require(devSettings.width == 1280, "H6e [Device] duplicate width keeps first value 1280");
	}

	// Clean up mod runtime state
	{
		const auto emptyIni = dir / "empty_h6e.ini";
		WriteUtf8TextFile(emptyIni, "[Constants]\n");
		DX12ModRuntimeLoad(emptyIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
		DX12ModRefreshRuntimeStateAfterReload();
		DX12DeviceConfig::Reset();
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6e zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6e Device, Loader, Logging, System & INI Validation Parity");
}

// ============================================================================
// Batch H6f: Hunting, Frame Analysis (F8), Overlay, Profiling & MCP Parity
// ============================================================================
void TestH6fHuntingFaOverlayMcpParity(IDXGIFactory4 *factory, ID3D12Device *rawDevice)
{
	H6Require(factory != nullptr && rawDevice != nullptr, "H6f factory and WARP device available");
	H6GpuContext ctx(rawDevice);

	const auto dir = std::filesystem::temp_directory_path() /
		("dx12_h6f_parity_" + std::to_string(GetCurrentProcessId()));
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const auto shaderFixesDir = dir / L"ShaderFixes";
	std::filesystem::create_directories(shaderFixesDir, ec);

	auto readText = [](const std::filesystem::path &p) -> std::string {
		std::ifstream f(p, std::ios::binary);
		if (!f)
			return {};
		return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	};
	auto loadIni = [&](const std::string &iniText) {
		const auto iniPath = dir / L"d3dx.ini";
		WriteUtf8TextFile(iniPath, iniText);
		bool hasWarnings = false;
		bool hasErrors = false;
		H6Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, &hasWarnings, &hasErrors, DX12ModLoadReason::UserReload),
			"H6f load d3dx.ini");
		H6Require(!hasErrors, "H6f d3dx.ini had no parse errors");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	auto hex64 = [](UINT64 h) -> std::string {
		char buf[20];
		std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
		return buf;
	};

	// =========================================================================
	// Part 1: Frame Analysis (F8) Parity
	// =========================================================================
	{
		// 1a. All 6 shader stages in BuildShaderHashNamePart & HasAnyShaderHash + contamination + hold frame prefix
		DX12PsoShaderInfo fullInfo{};
		fullInfo.hasVS = true; fullInfo.vs = 0x1111111111111111ULL;
		fullInfo.hasPS = true; fullInfo.ps = 0x5555555555555555ULL;
		auto fullExtra = std::make_shared<DX12TessellationAndGeometryShaders>();
		fullExtra->hull.hash = 0x2222222222222222ULL;
		fullExtra->domain.hash = 0x3333333333333333ULL;
		fullExtra->geometry.hash = 0x4444444444444444ULL;
		fullInfo.extraGraphics = fullExtra;
		wchar_t stageBuf[160]{};
		DX12ResourceDumpNaming::BuildShaderHashNamePart(fullInfo, stageBuf, ARRAYSIZE(stageBuf));
		const std::wstring stageStr(stageBuf);
		H6Require(stageStr.find(L"-vs1111111111111111") != std::wstring::npos &&
			stageStr.find(L"-hs2222222222222222") != std::wstring::npos &&
			stageStr.find(L"-ds3333333333333333") != std::wstring::npos &&
			stageStr.find(L"-gs4444444444444444") != std::wstring::npos &&
			stageStr.find(L"-ps5555555555555555") != std::wstring::npos,
			"H6f BuildShaderHashNamePart emits all graphics stages vs/hs/ds/gs/ps");

		DX12PsoShaderInfo gsOnly{};
		auto gsExtra = std::make_shared<DX12TessellationAndGeometryShaders>();
		gsExtra->geometry.hash = 0x4444444444444444ULL;
		gsOnly.extraGraphics = gsExtra;
		H6Require(DX12ResourceDumpNaming::HasAnyShaderHash(gsOnly),
			"H6f HasAnyShaderHash recognizes GS/HS/DS-only info");

		// BuildPerCallLinkName: hold per-event captureFrameNumber + resource hash + =!<MUCS>! contamination tag
		auto contTex = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		ID3D12Resource *rawContTex = DX12WrapperRuntimeUtils::UnwrapResource(contTex.Get());
		DX12MarkResourceHashContaminated(rawContTex, 0, nullptr, 0,
			DX12HashContaminationMap | DX12HashContaminationUpdate, true);
		DumpTask linkTask;
		linkTask.sourceKind = DumpTaskSource::Descriptor;
		linkTask.source = rawContTex;
		linkTask.isTexture = true;
		linkTask.captureFrameNumber = 3;
		linkTask.binding.drawId = 7;
		linkTask.binding.bindSpace = "graphics_cbv_srv_uav";
		linkTask.binding.rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		linkTask.binding.shaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		linkTask.binding.shaderRegister = 0;
		linkTask.binding.descriptor.kind = DescriptorKind::SRV;
		linkTask.binding.shaderInfo = fullInfo;
		wchar_t perCallBuf[MAX_PATH]{};
		DX12ResourceDumpNaming::BuildPerCallLinkName(
			linkTask, DX12AnalysisOptions::Hold, true, 1, L"dds", perCallBuf, ARRAYSIZE(perCallBuf), 0xdeadbeefu);
		const std::wstring perCallStr(perCallBuf);
		H6Require(perCallStr.find(L"3.d000007-ps-t0-deadbeef=!MU!") != std::wstring::npos,
			"H6f BuildPerCallLinkName uses event captureFrameNumber, resource hash, and =!MU! contamination tag");
		DX12ForgetResourceHashContamination(rawContTex);

		// 1b. determine_vb_count (ComputeMaxVertexCountFromIndexBytes) for R16_UINT and R32_UINT
		const uint16_t ib16[] = { 0, 1, 2, 10, 11, 12 };
		UINT vCount = 0;
		H6Require(DX12ResourceDumpFileWriter::ComputeMaxVertexCountFromIndexBytes(
				ib16, sizeof(ib16), DXGI_FORMAT_R16_UINT, 0, 3, 0, &vCount) && vCount == 3,
			"H6f determine_vb_count R16_UINT subrange [0..2] -> 3 vertices");
		H6Require(DX12ResourceDumpFileWriter::ComputeMaxVertexCountFromIndexBytes(
				ib16, sizeof(ib16), DXGI_FORMAT_R16_UINT, 0, 6, 0, &vCount) && vCount == 13,
			"H6f determine_vb_count R16_UINT full range -> 13 vertices");
		const uint32_t ib32[] = { 5, 9, 4 };
		H6Require(DX12ResourceDumpFileWriter::ComputeMaxVertexCountFromIndexBytes(
				ib32, sizeof(ib32), DXGI_FORMAT_R32_UINT, 0, 3, 0, &vCount) && vCount == 10,
			"H6f determine_vb_count R32_UINT -> 10 vertices");

		// 1c. NTFS hardlink rotation + Windows .lnk shortcut fallback
		const auto linkDir = dir / L"link_test";
		const auto linkDedupe = linkDir / L"deduped";
		std::filesystem::create_directories(linkDedupe, ec);
		const auto dedupeTarget = linkDedupe / L"sample.buf";
		WriteUtf8TextFile(dedupeTarget, "H6f-Link-Payload-12345");
		const char *k1 = DX12ResourceDumpFileWriter::CreateDedupedFileLink(
			(linkDir / L"link1.buf").native(), dedupeTarget.native(), false, 2, true);
		const char *k2 = DX12ResourceDumpFileWriter::CreateDedupedFileLink(
			(linkDir / L"link2.buf").native(), dedupeTarget.native(), false, 2, true);
		const char *k3 = DX12ResourceDumpFileWriter::CreateDedupedFileLink(
			(linkDir / L"link3.buf").native(), dedupeTarget.native(), false, 2, true);
		H6Require(k1 && std::strcmp(k1, "hardlink") == 0, "H6f first deduped link creates hardlink");
		H6Require(k2 && std::strcmp(k2, "hardlink_rotated") == 0, "H6f hardlink limit triggers in-place rotation");
		H6Require(k3 && (std::strcmp(k3, "hardlink") == 0 || std::strcmp(k3, "hardlink_rotated") == 0),
			"H6f post-rotation hardlink succeeds");
		H6Require(readText(linkDir / L"link1.buf") == "H6f-Link-Payload-12345" &&
			readText(linkDir / L"link2.buf") == "H6f-Link-Payload-12345" &&
			readText(linkDir / L"link3.buf") == "H6f-Link-Payload-12345",
			"H6f all pre- and post-rotation hardlinks retain exact file bytes");
		const char *kShortcut = DX12ResourceDumpFileWriter::CreateDedupedFileLink(
			(linkDir / L"shortcut_test.buf").native(), dedupeTarget.native(), false, 1020, false);
		H6Require(kShortcut && std::strcmp(kShortcut, "shortcut") == 0 &&
			std::filesystem::exists(linkDir / L"shortcut_test.buf.lnk"),
			"H6f hardlink failure falls back to Windows .lnk shortcut");

		// 1d. TEXTURE1D / TEXTURE3D .dsc + dump_on_unmap .dsc + declared PS SRV filter + F8 log.txt / ShaderUsage.txt / determine_vb_count
		const char *vsSrc =
			"struct VSIn { float4 pos : POSITION; };\n"
			"float4 main(VSIn v) : SV_Position { return v.pos; }\n";
		const char *psSrc =
			"Texture2D<float4> tex0 : register(t0);\n"
			"SamplerState smp0 : register(s0);\n"
			"float4 main(float4 pos : SV_Position) : SV_Target { return tex0.Sample(smp0, float2(0.5, 0.5)); }\n";
		ComPtr<ID3DBlob> vsBlob, psBlob, errBlob, rsBlob;
		H6CheckHr(D3DCompile(vsSrc, std::strlen(vsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob),
			"H6f compile FA VS");
		H6CheckHr(D3DCompile(psSrc, std::strlen(psSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob),
			"H6f compile FA PS (declares only t0)");

		// Root sig exposes 2 SRVs (t0 and t1) in one table so we can prove undeclared t1 is skipped!
		D3D12_DESCRIPTOR_RANGE srvRange{};
		srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		srvRange.NumDescriptors = 2;
		srvRange.BaseShaderRegister = 0;
		srvRange.RegisterSpace = 0;
		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.DescriptorTable.NumDescriptorRanges = 1;
		rootParam.DescriptorTable.pDescriptorRanges = &srvRange;
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_STATIC_SAMPLER_DESC staticSmp{};
		staticSmp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		staticSmp.AddressU = staticSmp.AddressV = staticSmp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		staticSmp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.NumParameters = 1;
		rsDesc.pParameters = &rootParam;
		rsDesc.NumStaticSamplers = 1;
		rsDesc.pStaticSamplers = &staticSmp;
		rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		H6CheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob), "H6f serialize FA RS");
		ComPtr<ID3D12RootSignature> faRs;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&faRs)), "H6f create FA RS");

		D3D12_INPUT_ELEMENT_DESC inputElems[1] = {};
		inputElems[0].SemanticName = "POSITION";
		inputElems[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		inputElems[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = faRs.Get();
		psoDesc.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
		psoDesc.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
		psoDesc.InputLayout = { inputElems, 1 };
		psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		psoDesc.SampleMask = UINT_MAX;
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.NumRenderTargets = 1;
		psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		psoDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12PipelineState> faPso;
		H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&faPso)), "H6f create FA PSO");

		// Verify ShouldSkipUndeclaredPixelSrv directly on reflected PS hash
		DX12PsoShaderInfo faPsoInfo{};
		H6Require(DX12GetPipelineStateShaderInfo(static_cast<ID3D12PipelineState *>(DX12Wrapper::Unwrap(faPso.Get())), &faPsoInfo) &&
			faPsoInfo.hasPS, "H6f FA PSO shader info recorded");
		std::unordered_map<uint64_t, DX12ResourceDump::ShaderSrvDeclarationMask> srvCache;
		DX12FrameResourceBinding bT0{};
		bT0.drawId = 1;
		bT0.bindSpace = "graphics_cbv_srv_uav";
		bT0.rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		bT0.shaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		bT0.shaderRegister = 0;
		bT0.descriptor.kind = DescriptorKind::SRV;
		bT0.shaderInfo = faPsoInfo;
		DX12FrameResourceBinding bT1 = bT0;
		bT1.shaderRegister = 1;
		H6Require(!DX12ResourceDump::ShouldSkipUndeclaredPixelSrv(bT0, srvCache),
			"H6f declared PS SRV slot t0 is NOT skipped");
		H6Require(DX12ResourceDump::ShouldSkipUndeclaredPixelSrv(bT1, srvCache),
			"H6f undeclared PS SRV slot t1 IS skipped via reflection");

		// Verify TEXTURE1D and TEXTURE3D descriptions via DX12ResourceDumpIndexWriter
		D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC tex1dDesc{};
		tex1dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		tex1dDesc.Width = 16;
		tex1dDesc.Height = 1;
		tex1dDesc.DepthOrArraySize = 1;
		tex1dDesc.MipLevels = 1;
		tex1dDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		tex1dDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex1d;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex1dDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&tex1d)), "H6f create Texture1D");

		D3D12_RESOURCE_DESC tex3dDesc{};
		tex3dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		tex3dDesc.Width = 4;
		tex3dDesc.Height = 4;
		tex3dDesc.DepthOrArraySize = 4;
		tex3dDesc.MipLevels = 1;
		tex3dDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		tex3dDesc.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> tex3d;
		H6CheckHr(ctx.wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex3dDesc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&tex3d)), "H6f create Texture3D");

		const auto dscDir = dir / L"dsc_1d_3d";
		std::filesystem::create_directories(dscDir, ec);
		DX12AnalysisOptions::Selection dscSel{};
		dscSel.settings.options = DX12AnalysisOptions::DefaultOptions | DX12AnalysisOptions::Description;
		DX12ResourceDumpIndexWriter dscWriter(dscDir.c_str(), 0, dscSel);
		auto makeTexDescTask = [&](ID3D12Resource *res, const D3D12_RESOURCE_DESC &desc) {
			DumpTask t;
			t.sourceKind = DumpTaskSource::Output;
			t.isTexture = true;
			t.desc = desc;
			t.binding.bindSpace = "output";
			t.binding.descriptor.kind = DescriptorKind::RTV;
			ID3D12Resource *raw = DX12WrapperRuntimeUtils::UnwrapResource(res);
			t.binding.descriptor.resource = raw;
			t.binding.descriptor.hasResourceDesc = true;
			t.binding.descriptor.resourceDesc = desc;
			auto cap = std::make_shared<DX12OutputDescriptor>();
			cap->tracked = true;
			cap->descriptor = t.binding.descriptor;
			raw->AddRef();
			cap->retainedResource.reset(raw, [](ID3D12Resource *r) {
				if (r)
					r->Release();
			});
			t.outputBinding.kind = DescriptorKind::RTV;
			t.outputBinding.captured = cap;
			return t;
		};
		const wchar_t *dsc1d = dscWriter.Description(makeTexDescTask(tex1d.Get(), tex1dDesc), tex1dDesc);
		const wchar_t *dsc3d = dscWriter.Description(makeTexDescTask(tex3d.Get(), tex3dDesc), tex3dDesc);
		H6Require(dsc1d && std::wstring(dsc1d).starts_with(L"texture1d-") &&
			readText(dscDir / dsc1d).find("type=Texture1D") != std::string::npos,
			"H6f DX12ResourceDumpIndexWriter emits Texture1D .dsc");
		H6Require(dsc3d && std::wstring(dsc3d).starts_with(L"texture3d-") &&
			readText(dscDir / dsc3d).find("type=Texture3D") != std::string::npos,
			"H6f DX12ResourceDumpIndexWriter emits Texture3D .dsc");

		// End-to-end real WARP F8 Frame Analysis capture!
		// Create 32-vertex VB + IB referencing ONLY vertices 0..3 -> determine_vb_count must trim VB .txt to 4 vertices!
		std::vector<float> vbVerts(32 * 4, 0.0f);
		vbVerts[0] = -0.5f; vbVerts[1] = -0.5f; vbVerts[3] = 1.0f;
		vbVerts[4] = 0.0f;  vbVerts[5] = 0.5f;  vbVerts[7] = 1.0f;
		vbVerts[8] = 0.5f;  vbVerts[9] = -0.5f; vbVerts[11] = 1.0f;
		vbVerts[12] = 0.25f; vbVerts[13] = 0.25f; vbVerts[15] = 1.0f;
		for (size_t v = 4; v < 32; ++v) {
			vbVerts[v * 4 + 0] = 99.0f;
			vbVerts[v * 4 + 3] = 1.0f;
		}
		const std::array<uint16_t, 6> ibIndices = { 0, 1, 2, 1, 2, 3 };
		auto vbRes = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), vbVerts.size() * sizeof(float), vbVerts.data());
		auto ibRes = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), sizeof(ibIndices), ibIndices.data());
		auto rtTex = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		auto srvTex0 = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		auto srvTex1 = CreateH6Texture2D(ctx.wrappedDevice.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)), "H6f create SRV heap");
		const UINT inc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateShaderResourceView(srvTex0.Get(), nullptr, srvCpu);
		srvCpu.ptr += inc;
		ctx.wrappedDevice->CreateShaderResourceView(srvTex1.Get(), nullptr, srvCpu);

		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "H6f create RTV heap");
		const auto rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rtTex.Get(), nullptr, rtvCpu);

		loadIni(
			"[Rendering]\n"
			"override_directory = " + shaderFixesDir.string() + "\n"
			"dump_usage = 1\n"
			"[Hunting]\n"
			"hunting = 1\n"
			"analyse_options = dump_tex dump_vb dump_ib dump_rt desc dds buf txt\n");

		DX12ClearShaderRuntimeUsage();
		// Record an extra contaminated resource summary to verify orig_hash + hash_contaminated in ShaderUsage.txt!
		D3D12_RESOURCE_DESC fakeCopyDesc{};
		fakeCopyDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		fakeCopyDesc.Width = 256;
		DX12RecordResourceUsageSummary("CopySource", 0xCAFEBABEu, 0x11223344u, true, fakeCopyDesc);

		const auto faDir = dir / L"FrameAnalysis-h6f";
		wchar_t faDirBuf[MAX_PATH]{};
		UINT64 faSession = 0;
		H6Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(faDir.c_str()), "H6f begin audit FA dir");
		DX12FrameAnalysis::RequestCapture();
		DX12FrameAnalysis::BeginCapture();
		H6Require(DX12FrameAnalysisState::GetPath(faDirBuf, ARRAYSIZE(faDirBuf), &faSession), "H6f F8 capture dir active");
		DX12CaptureLedger::BeginCapture(faSession);
		const UINT64 ledgerId = DX12CaptureLedger::CurrentCaptureSessionId();

		// Also exercise WriteImmediateUpdateBuffer with Description -> must emit .dsc!
		const uint32_t immBuf[4] = { 1, 2, 3, 4 };
		H6Require(DX12FrameAnalysis::WriteImmediateUpdateBuffer(L"unmap", vbRes.Get(), immBuf, sizeof(immBuf),
			DX12AnalysisOptions::Binary | DX12AnalysisOptions::Description),
			"H6f WriteImmediateUpdateBuffer with Description succeeds");
		bool sawImmediateDsc = false;
		for (const auto &entry : std::filesystem::directory_iterator(faDir)) {
			const auto fn = entry.path().filename().wstring();
			if (fn.find(L"unmap-") != std::wstring::npos && fn.ends_with(L".dsc"))
				sawImmediateDsc = true;
		}
		H6Require(sawImmediateDsc, "H6f dump_on_unmap emits companion .dsc when Description option is set");

		// Execute real WARP indexed draw while F8 capture is active
		ctx.Reset();
		D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ID3D12DescriptorHeap *heaps[1] = { srvHeap.Get() };
		ctx.list->SetDescriptorHeaps(1, heaps);
		ctx.list->SetGraphicsRootSignature(faRs.Get());
		ctx.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		ctx.list->SetPipelineState(faPso.Get());
		const D3D12_VERTEX_BUFFER_VIEW vbv{ vbRes->GetGPUVirtualAddress(), static_cast<UINT>(vbVerts.size() * sizeof(float)), 16 };
		const D3D12_INDEX_BUFFER_VIEW ibv{ ibRes->GetGPUVirtualAddress(), sizeof(ibIndices), DXGI_FORMAT_R16_UINT };
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawIndexedInstanced(6, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12BindingTracker::DrainPendingEvents("h6f_fa");
		DX12CaptureLedger::EndCapture(ledgerId, faSession);
		DX12DumpFrameAnalysis(faSession);
		DX12FrameAnalysis::EndCapture(faSession);
		DX12FrameAnalysis::End(faSession);
		DX12CaptureLedger::Clear(ledgerId);

		// Verify companion human-readable FrameAnalysis-*/log.txt
		const std::string faLogTxt = readText(faDir / L"log.txt");
		H6Require(faLogTxt.find("3DMigoto DX12 Frame Analysis Log") != std::string::npos &&
			faLogTxt.find("--- Dump Timing Summary ---") != std::string::npos &&
			faLogTxt.find("dhash=") != std::string::npos,
			"H6f F8 writes companion human-readable log.txt with dhash and timing summary");

		// Verify FrameAnalysis-*/ShaderUsage.txt with 5 resource summary sections + orig_hash + hash_contaminated
		const std::string faUsageTxt = readText(faDir / L"ShaderUsage.txt");
		H6Require(faUsageTxt.find("<PixelShader") != std::string::npos &&
			faUsageTxt.find("<Register hash=") != std::string::npos &&
			faUsageTxt.find("<RenderTarget hash=") != std::string::npos &&
			faUsageTxt.find("<CopySource hash=\"cafebabe\" orig_hash=\"11223344\" hash_contaminated=\"true\"") != std::string::npos,
			"H6f F8 writes FrameAnalysis-*/ShaderUsage.txt with resource summaries, orig_hash, and hash_contaminated");

		// Verify per-call links emitted by default + .dsc linked + undeclared ps-t1 skipped + VB .txt trimmed to 4 vertices!
		bool sawPerCallT0 = false, sawPerCallT1 = false, sawPerCallDsc = false, sawTrimmedVb = false;
		for (const auto &entry : std::filesystem::directory_iterator(faDir)) {
			if (!entry.is_regular_file())
				continue;
			const std::wstring fn = entry.path().filename().wstring();
			if (fn.find(L"-ps-t0-") != std::wstring::npos && fn.ends_with(L".dds"))
				sawPerCallT0 = true;
			if (fn.find(L"-ps-t1-") != std::wstring::npos)
				sawPerCallT1 = true;
			if (fn.find(L"-ps-t0-") != std::wstring::npos && fn.ends_with(L".dsc"))
				sawPerCallDsc = true;
			if (fn.find(L"-vb0-") != std::wstring::npos && fn.ends_with(L".txt")) {
				const std::string vbTxt = readText(entry.path());
				if (vbTxt.find("vb0[3]+000 POSITION:") != std::string::npos &&
					vbTxt.find("vb0[4]+000 POSITION:") == std::string::npos) {
					sawTrimmedVb = true;
				}
			}
		}
		H6Require(sawPerCallT0, "H6f F8 emits per-call link for declared ps-t0 by default");
		H6Require(!sawPerCallT1, "H6f F8 filters out undeclared ps-t1 via shader reflection");
		H6Require(sawPerCallDsc, "H6f F8 links .dsc description files alongside per-call dumps");
		H6Require(sawTrimmedVb, "H6f F8 determine_vb_count trims 32-vertex VB text dump to 4 IB-referenced vertices");

		std::filesystem::remove_all(faDir, ec);
		ctx.DumpDebugMessages();
		H6Require(ctx.debugErrorCount == 0, "H6f Part 1 zero D3D12 debug layer errors");
	}

	// =========================================================================
	// Part 2: Hunting Parity (hlsl+asm no-conflict + Original ASM + live reload,
	//         clipboard-only touch, draw-correlated Mark* co-occurrences,
	//         ShaderRegex OSD infoText & unlink, eager reload_fixes compile errors)
	// =========================================================================
	{
		const char *vsSrcA = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0.1, 0.2, 0.0, 1.0); }";
		const char *vsSrcB = "float4 main(uint id : SV_VertexID) : SV_Position { return float4(-0.1, -0.2, 0.0, 1.0); }";
		const char *psSrcA = "float4 main() : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }";
		const char *psSrcB = "float4 main() : SV_Target { return float4(0.75, 0.25, 0.5, 1.0); }";
		ComPtr<ID3DBlob> vsA, vsB, psA, psB, err, rsBlob;
		H6CheckHr(D3DCompile(vsSrcA, std::strlen(vsSrcA), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsA, &err), "H6f compile vsA");
		H6CheckHr(D3DCompile(vsSrcB, std::strlen(vsSrcB), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsB, &err), "H6f compile vsB");
		H6CheckHr(D3DCompile(psSrcA, std::strlen(psSrcA), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psA, &err), "H6f compile psA");
		H6CheckHr(D3DCompile(psSrcB, std::strlen(psSrcB), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psB, &err), "H6f compile psB");
		const UINT64 vsAHash = DX12ModHashShaderBytecode(vsA->GetBufferPointer(), vsA->GetBufferSize());
		const UINT64 psAHash = DX12ModHashShaderBytecode(psA->GetBufferPointer(), psA->GetBufferSize());
		const UINT64 psBHash = DX12ModHashShaderBytecode(psB->GetBufferPointer(), psB->GetBufferSize());

		D3D12_ROOT_SIGNATURE_DESC emptyRsDesc{};
		H6CheckHr(D3D12SerializeRootSignature(&emptyRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &err), "H6f serialize hunt RS");
		ComPtr<ID3D12RootSignature> huntRs;
		H6CheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
			IID_PPV_ARGS(&huntRs)), "H6f create hunt RS");
		auto makePso = [&](ID3DBlob *v, ID3DBlob *p) {
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = huntRs.Get();
			pd.VS = { v->GetBufferPointer(), v->GetBufferSize() };
			pd.PS = { p->GetBufferPointer(), p->GetBufferSize() };
			pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			pd.SampleMask = UINT_MAX;
			pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			pd.NumRenderTargets = 1;
			pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
			pd.SampleDesc.Count = 1;
			ComPtr<ID3D12PipelineState> out;
			H6CheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&out)), "H6f create hunt PSO");
			return out;
		};
		auto psoA = makePso(vsA.Get(), psA.Get());
		auto psoB = makePso(vsB.Get(), psB.Get());
		const std::array<uint16_t, 3> ibAData = { 0, 1, 2 };
		const std::array<uint16_t, 6> ibBData = { 0, 1, 2, 2, 1, 0 };
		auto ibA = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), 64, ibAData.data());
		auto ibB = CreateH6UploadBuffer(ctx.wrappedDevice.Get(), 128, ibBData.data());
		const uint32_t ibAHash = DX12HashIaBufferContentView(ibA->GetGPUVirtualAddress(), 64, 0, DXGI_FORMAT_R16_UINT, 0);
		const uint32_t ibBHash = DX12HashIaBufferContentView(ibB->GetGPUVirtualAddress(), 128, 0, DXGI_FORMAT_R16_UINT, 0);
		H6Require(ibAHash != ibBHash, "H6f distinct IB hashes for co-occurrence test");

		// 2a. Draw-correlated co-occurrences: Draw 1 = (vsA, psA, ibA), Draw 2 = (vsB, psB, ibB)
		std::filesystem::remove_all(shaderFixesDir, ec);
		std::filesystem::create_directories(shaderFixesDir, ec);
		loadIni(
			"[Rendering]\n"
			"override_directory = " + shaderFixesDir.string() + "\n"
			"[Hunting]\n"
			"hunting = 1\n"
			"marking_actions = clipboard hlsl asm\n"
			"[ShaderRegexH6fOsd]\n"
			"shader_model = ps_5_0\n"
			"[ShaderRegexH6fOsd.Pattern]\n"
			"mov (o0\\.xyzw), l\\(0\\.750000,0\\.250000,0\\.500000,1\\.000000\\)\n"
			"[ShaderRegexH6fOsd.Pattern.Replace]\n"
			"mov $1, l(0.900000,0.100000,0.200000,1.000000)\n");

		auto rt = CreateH6Texture2D(ctx.wrappedDevice.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		D3D12_DESCRIPTOR_HEAP_DESC rhDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rHeap;
		H6CheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rhDesc, IID_PPV_ARGS(&rHeap)), "H6f hunt rtv heap");
		const auto rCpu = rHeap->GetCPUDescriptorHandleForHeapStart();
		ctx.wrappedDevice->CreateRenderTargetView(rt.Get(), nullptr, rCpu);

		DX12HuntResetSelection();
		DX12HuntNextVS();
		DX12HuntNextPS();
		DX12HuntNextIB();
		ctx.Reset();
		D3D12_VIEWPORT vp{ 0, 0, 4, 4, 0, 1 };
		D3D12_RECT sc{ 0, 0, 4, 4 };
		ctx.list->OMSetRenderTargets(1, &rCpu, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp);
		ctx.list->RSSetScissorRects(1, &sc);
		ctx.list->SetGraphicsRootSignature(huntRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Draw 1: psoA + ibA
		const D3D12_INDEX_BUFFER_VIEW ibvA{ ibA->GetGPUVirtualAddress(), 64, DXGI_FORMAT_R16_UINT };
		ctx.list->SetPipelineState(psoA.Get());
		ctx.list->IASetIndexBuffer(&ibvA);
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);

		// Draw 2: psoB + ibB (also triggers ShaderRegexH6fOsd match on psB!)
		const D3D12_INDEX_BUFFER_VIEW ibvB{ ibB->GetGPUVirtualAddress(), 128, DXGI_FORMAT_R16_UINT };
		ctx.list->SetPipelineState(psoB.Get());
		ctx.list->IASetIndexBuffer(&ibvB);
		ctx.list->DrawIndexedInstanced(6, 1, 0, 0, 0);
		ctx.ExecuteAndWait();
		DX12HuntOnPresent();

		// Select vsA explicitly
		const std::string vsAHex = hex64(vsAHash);
		const std::wstring vsAHexW(vsAHex.begin(), vsAHex.end());
		for (int s = 0; s < 4; ++s) {
			wchar_t buf[2048]{};
			DX12HuntComposeOverlayText(buf, ARRAYSIZE(buf));
			if (std::wstring(buf).find(vsAHexW) != std::wstring::npos)
				break;
			DX12HuntNextVS();
		}
		DX12HuntCopySelectedHash(HuntCopyTarget::VS);
		const std::string markLog = DX12HuntGetLastMarkLog();
		char ibAHex[16], ibBHex[16];
		std::snprintf(ibAHex, sizeof(ibAHex), "%08x", ibAHash);
		std::snprintf(ibBHex, sizeof(ibBHex), "%08x", ibBHash);
		H6Require(markLog.find(hex64(psAHash)) != std::string::npos &&
			markLog.find(hex64(psBHash)) == std::string::npos,
			"H6f Mark VS logs only draw-correlated peer psA (excludes unrelated psB)");
		H6Require(markLog.find(ibAHex) != std::string::npos &&
			markLog.find(ibBHex) == std::string::npos,
			"H6f Mark VS logs only draw-correlated ibA (excludes unrelated ibB)");

		// Verify marking_actions = hlsl asm wrote ONLY _replace.txt (with Original ASM) and NO conflicting .txt
		const auto vsAReplace = shaderFixesDir / (vsAHex + "-vs_replace.txt");
		const auto vsAAsm = shaderFixesDir / (vsAHex + "-vs.txt");
		H6Require(std::filesystem::exists(vsAReplace) && !std::filesystem::exists(vsAAsm),
			"H6f marking_actions=hlsl asm writes only _replace.txt when HLSL compiles cleanly");
		H6Require(readText(vsAReplace).find("Original ASM") != std::string::npos,
			"H6f marking_actions=hlsl includes Original ASM comment block");

		// 2b. Clipboard-only mark still touches already-dumped .txt mtime
		SYSTEMTIME oldSys{};
		oldSys.wYear = 2020; oldSys.wMonth = 1; oldSys.wDay = 1;
		FILETIME oldFt{};
		H6Require(SystemTimeToFileTime(&oldSys, &oldFt) != 0, "H6f build 2020 FILETIME");
		{
			HANDLE fh = CreateFileW(vsAReplace.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			H6Require(fh != INVALID_HANDLE_VALUE && SetFileTime(fh, nullptr, nullptr, &oldFt) != 0, "H6f age vsAReplace");
			CloseHandle(fh);
		}
		DX12HuntSetMarkingActions(DX12HuntMarkingAction::Clipboard);
		DX12HuntCopySelectedHash(HuntCopyTarget::VS);
		WIN32_FILE_ATTRIBUTE_DATA touchedAttr{};
		H6Require(GetFileAttributesExW(vsAReplace.c_str(), GetFileExInfoStandard, &touchedAttr) != 0 &&
			CompareFileTime(&touchedAttr.ftLastWriteTime, &oldFt) > 0,
			"H6f clipboard-only Mark* still touches existing ShaderFix mtime");

		// 2c. Hunting OSD shows ShaderRegex header for psB AND non-// first line for vsA
		WriteUtf8TextFile(vsAReplace, "cbuffer NonCommentFirstLine : register(b0) { float4 c; };\nfloat4 main() : SV_Position { return c; }\n");
		DX12HuntClearShaderInfoCache();
		const std::string psBHex = hex64(psBHash);
		const std::wstring psBHexW(psBHex.begin(), psBHex.end());
		for (int s = 0; s < 4; ++s) {
			wchar_t buf[2048]{};
			DX12HuntComposeOverlayText(buf, ARRAYSIZE(buf));
			if (std::wstring(buf).find(psBHexW) != std::wstring::npos)
				break;
			DX12HuntNextPS();
		}
		wchar_t osdBuf[2048]{};
		DX12HuntComposeOverlayText(osdBuf, ARRAYSIZE(osdBuf));
		const std::wstring osdStr(osdBuf);
		H6Require(osdStr.find(L"VS: cbuffer NonCommentFirstLine") != std::wstring::npos,
			"H6f Hunting OSD displays non-// first line of ShaderFixes file");
		H6Require(osdStr.find(L"PS: ShaderRegex: ShaderRegexH6fOsd") != std::wstring::npos,
			"H6f Hunting OSD displays matched ShaderRegex group infoText");

		// 2d. marking_actions = regex dumps with // MANUALLY DUMPED header & unlinks ShaderRegex
		DX12HuntSetMarkingActions(DX12HuntMarkingAction::Regex | DX12HuntMarkingAction::Clipboard);
		DX12HuntCopySelectedHash(HuntCopyTarget::PS);
		const auto psBRegexDump = shaderFixesDir / (psBHex + "-ps.txt");
		H6Require(std::filesystem::exists(psBRegexDump), "H6f marking_actions=regex writes patched ps.txt");
		H6Require(readText(psBRegexDump).find("// MANUALLY DUMPED") != std::string::npos,
			"H6f marking_actions=regex prepends // MANUALLY DUMPED header");
		std::wstring postUnlinkInfo;
		H6Require(!DX12ModLookupShaderRegexInfoText(psBHash, &postUnlinkInfo),
			"H6f dumping marked shader unlinks active ShaderRegex for that hash");

		// 2e. Eager reload_fixes compile validation surfaces broken HLSL immediately to overlay
		DX12OverlayStatusState::ClearNotices();
		const auto brokenPath = shaderFixesDir / (hex64(psAHash) + "-ps_replace.txt");
		WriteUtf8TextFile(brokenPath, "float4 main() : SV_Target { return THIS_IS_A_SYNTAX_ERROR; }\n");
		const bool reloadOk = DX12ModReloadShaderFixesOnly(false);
		H6Require(!reloadOk, "H6f DX12ModReloadShaderFixesOnly detects syntax error eagerly");
		std::vector<DX12OverlayNotice> errNotices;
		H6Require(DX12OverlayStatusState::CollectActiveNotices(errNotices) && !errNotices.empty() &&
			errNotices.front().severity == DX12OverlayNoticeSeverity::Dire,
			"H6f eager reload_fixes compile error posts Dire overlay notice immediately");
		std::filesystem::remove(brokenPath, ec);
		ctx.DumpDebugMessages();
		H6Require(ctx.debugErrorCount == 0, "H6f Part 2 zero D3D12 debug layer errors");
	}

	ComPtr<IDXGISwapChain1> sharedSwapChain;

	// =========================================================================
	// Part 3: Overlay Severity Priority + Word-Wrap/Monospace + Profiling CTO_WARNING
	// =========================================================================
	{
		// 3a. 5-level severity priority: 12 Info notices must NEVER evict Dire/Warning/WarningMonospace
		DX12OverlayStatusState::SetShowWarnings(true);
		DX12OverlayStatusState::ClearNotices();
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Dire, L"H6f Critical Dire Error", 20000);
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Warning, L"H6f Important Warning", 10000);
		DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::WarningMonospace,
			L"H6f Monospace Warning Line With Enough Words To Wrap Cleanly On A 256px SwapChain", 10000);
		for (int i = 0; i < 12; ++i) {
			const std::wstring info = L"H6f Info Flood #" + std::to_wstring(i);
			DX12OverlayStatusState::PostNotice(DX12OverlayNoticeSeverity::Info, info.c_str(), 2000);
		}
		std::vector<DX12OverlayNotice> prioritized;
		H6Require(DX12OverlayStatusState::CollectActiveNotices(prioritized, 500000ULL) &&
			prioritized.size() == DX12OverlayStatusState::kMaxNotices,
			"H6f prioritized overlay collects up to 10 active notices");
		H6Require(prioritized[0].severity == DX12OverlayNoticeSeverity::Dire &&
			prioritized[1].severity == DX12OverlayNoticeSeverity::Warning &&
			prioritized[2].severity == DX12OverlayNoticeSeverity::WarningMonospace &&
			prioritized[2].monospace &&
			prioritized[3].severity == DX12OverlayNoticeSeverity::Info,
			"H6f severity queues prevent Info flood from evicting Dire/Warning/WarningMonospace");

		// 3b. Real WARP native overlay render exercising wrapped monospace notice + hunting marking_mode bar
		DX12HuntSetMarkingMode(DX12HuntMarkingMode::Pink);
		ComPtr<IDXGIFactory4> wrappedFactory = factory;
		void *fPtr = wrappedFactory.Detach();
		H6Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &fPtr), "H6f wrap factory for overlay");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(fPtr));
		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 256;
		scDesc.Height = 256;
		scDesc.BufferCount = 2;
		scDesc.SampleDesc.Count = 1;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		ComPtr<IDXGISwapChain1> sc;
		H6CheckHr(wrappedFactory->CreateSwapChainForComposition(ctx.queue.Get(), &scDesc, nullptr, &sc),
			"H6f create overlay composition swapchain");
		H6CheckHr(sc->Present(0, 0), "H6f Present renders wrapped monospace notice and hunting mode banner");
		ctx.WaitIdle();
		sharedSwapChain = sc;
		DX12OverlayStatusState::ClearNotices();

		// 3c. Profiling Mode::CtoWarning + cycle skip when empty + Mod op summary counters
		DX12ProfilingHud::ClearCtoWarnings();
		DX12ProfilingHud::ResetModSummary();
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::TopCommands);
		DX12ProfilingHud::CycleMode();
		H6Require(DX12ProfilingHud::GetMode() == DX12ProfilingHud::Mode::Off,
			"H6f CycleMode skips CtoWarning when no CTO warnings exist");

		loadIni(
			"[Constants]\n"
			"global $h6f_cto = 0\n"
			"[TextureOverrideH6fCto]\n"
			"hash = 12345678\n"
			"post $h6f_cto = 1\n");
		H6Require(DX12ProfilingHud::HasCtoWarnings(),
			"H6f post action in [TextureOverride*] populates CTO warnings");
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::TopCommands);
		DX12ProfilingHud::CycleMode();
		H6Require(DX12ProfilingHud::GetMode() == DX12ProfilingHud::Mode::CtoWarning,
			"H6f CycleMode visits CtoWarning when CTO warnings are present");
		DX12ProfilingHud::AddModOpShaderOverride(5);
		DX12ProfilingHud::AddModOpTextureOverride(3);
		DX12ProfilingHud::AddModOpCustomShader(2);
		DX12ProfilingWindow win{};
		win.frames = 60;
		win.frameIntervalUs = 1000000;
		char profBuf[DX12ProfilingHud::kTextBytes]{};
		const size_t ctoLen = DX12ProfilingText::Format(
			profBuf, sizeof(profBuf), DX12ProfilingHud::Mode::CtoWarning, win, nullptr, 0);
		const std::string ctoText(profBuf, ctoLen);
		H6Require(ctoText.find("CTO Warning") != std::string::npos &&
			ctoText.find("TextureOverrideH6fCto") != std::string::npos &&
			ctoText.find("shader_overrides=5") != std::string::npos &&
			ctoText.find("texture_overrides=3") != std::string::npos,
			"H6f CtoWarning page formats CTO offending lines and Mod operation summary");
		DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
		ctx.DumpDebugMessages();
		H6Require(ctx.debugErrorCount == 0, "H6f Part 3 zero D3D12 debug layer errors");
	}

	// =========================================================================
	// Part 4: MCP Parity (KEY show_original press/release/tap, HUNT pagination,
	//         SHADER_BYTES chunked download, CUSTOM GPU staging readback,
	//         TRACE_ARM filters + stack_symbols, TEXTURE_DHASH multi-slot + IB)
	// =========================================================================
	{
		// 4a. KEY show_original press/release/tap
		DX12HuntSetShowOriginal(false);
		const std::string soPress = DX12Mcp::DispatchForAudit("KEY\tshow_original\tpress\t0\t0");
		H6Require(DX12HuntIsShowingOriginal() && soPress.find("\"show_original\":true") != std::string::npos,
			"H6f MCP KEY show_original press enables ShowOriginal");
		const std::string soRelease = DX12Mcp::DispatchForAudit("KEY\tshow_original\trelease\t0\t0");
		H6Require(!DX12HuntIsShowingOriginal() && soRelease.find("\"show_original\":false") != std::string::npos,
			"H6f MCP KEY show_original release disables ShowOriginal");
		const std::string soTapOn = DX12Mcp::DispatchForAudit("KEY\tshow_original\ttap\t0\t0");
		H6Require(DX12HuntIsShowingOriginal() && soTapOn.find("\"show_original\":true") != std::string::npos,
			"H6f MCP KEY show_original tap toggles on");
		const std::string soTapOff = DX12Mcp::DispatchForAudit("KEY\tshow_original\ttap\t0\t0");
		H6Require(!DX12HuntIsShowingOriginal() && soTapOff.find("\"show_original\":false") != std::string::npos,
			"H6f MCP KEY show_original tap toggles off");

		// 4b. Structured paginated HUNT <target> <offset>
		const std::string huntVs = DX12Mcp::DispatchForAudit("HUNT\tvs\t0");
		H6Require(huntVs.find("\"target\":\"vs\"") != std::string::npos &&
			huntVs.find("\"items\":[") != std::string::npos &&
			huntVs.find("\"selected_index\":") != std::string::npos &&
			huntVs.find("\"next_offset\":") != std::string::npos,
			"H6f MCP HUNT vs 0 returns structured paginated JSON");
		const std::string huntBad = DX12Mcp::DispatchForAudit("HUNT\tinvalid_target\t0");
		H6Require(huntBad.find("\"error\"") != std::string::npos, "H6f MCP HUNT rejects unknown target");

		// 4c. Chunked SHADER_BYTES full bytecode download
		const std::string shaderMeta = DX12Mcp::DispatchForAudit("SHADER\t1");
		const auto bytesPos = shaderMeta.find("\"bytes\":");
		H6Require(bytesPos != std::string::npos, "H6f MCP SHADER 1 reports total byte size");
		const size_t totalShaderBytes = std::strtoull(shaderMeta.c_str() + bytesPos + 8, nullptr, 10);
		H6Require(totalShaderBytes >= 32, "H6f MCP SHADER 1 has non-empty bytecode");
		std::string fullStreamed;
		for (size_t off = 0; off < totalShaderBytes; off += 64) {
			const size_t chunkLen = (std::min)(size_t{ 64 }, totalShaderBytes - off);
			const std::string chunk = DX12Mcp::DispatchForAudit(
				"SHADER_BYTES\t1\t" + std::to_string(off) + "\t" + std::to_string(chunkLen));
			H6Require(chunk.size() == chunkLen + 1 && chunk[0] == 'B',
				"H6f MCP SHADER_BYTES returns exact binary chunk");
			fullStreamed.append(chunk.data() + 1, chunkLen);
		}
		H6Require(fullStreamed.size() == totalShaderBytes && fullStreamed.substr(0, 4) == "DXBC",
			"H6f MCP SHADER_BYTES reconstructs full DXBC bytecode without truncation");

		// 4d. CUSTOM GPU staging readback fallback on a real DEFAULT-heap UAV buffer (absent from CPU cache!)
		const char *csWriteSrc =
			"RWStructuredBuffer<uint> outBuf : register(u0);\n"
			"[numthreads(4, 1, 1)]\n"
			"void main(uint3 id : SV_DispatchThreadID) {\n"
			"    outBuf[id.x] = 0xA0B0C0D0u + id.x;\n"
			"}\n";
		const auto csFile = dir / L"h6f_write_uav.hlsl";
		WriteUtf8TextFile(csFile, csWriteSrc);
		loadIni(
			"[Constants]\n"
			"[ResourceMcpGpuUav]\n"
			"type = RWStructuredBuffer\n"
			"stride = 4\n"
			"array = 4\n"
			"[CustomShaderH6fWriteUav]\n"
			"cs = h6f_write_uav.hlsl\n"
			"cs-u0 = ResourceMcpGpuUav\n"
			"dispatch = 1, 1, 1\n"
			"[Present]\n"
			"run = CustomShaderH6fWriteUav\n");

		// Execute [Present] via real wrapped WARP swapchain so CustomShader populates ResourceMcpGpuUav on GPU!
		H6CheckHr(sharedSwapChain->Present(0, 0), "H6f Present runs CustomShaderH6fWriteUav");
		ctx.WaitIdle();
		const std::string customGpu = DX12Mcp::DispatchForAudit("CUSTOM\tResourceMcpGpuUav\t0\t16");
		H6Require(customGpu.size() == 17 && customGpu[0] == 'B',
			"H6f MCP CUSTOM falls back to GPU staging readback for default-heap UAV buffer");
		uint32_t gpuWords[4]{};
		std::memcpy(gpuWords, customGpu.data() + 1, sizeof(gpuWords));
		H6Require(gpuWords[0] == 0xA0B0C0D0u && gpuWords[1] == 0xA0B0C0D1u &&
			gpuWords[2] == 0xA0B0C0D2u && gpuWords[3] == 0xA0B0C0D3u,
			"H6f MCP CUSTOM GPU staging readback returns exact compute-written UAV words");

		// 4e. TRACE_ARM targeted filters + module+0xoffset stack symbolization
		const std::string traceArm = DX12Mcp::DispatchForAudit("TRACE_ARM\t2\t1\t0\top=map");
		const auto tidPos = traceArm.find("\"trace_id\":");
		H6Require(tidPos != std::string::npos, "H6f MCP TRACE_ARM with op=map filter succeeds");
		const UINT64 tid = std::strtoull(traceArm.c_str() + tidPos + 11, nullptr, 10);
		DX12Mcp::Record(DX12Mcp::Operation::Draw, nullptr, reinterpret_cast<const void *>(0x1111));
		DX12Mcp::Record(DX12Mcp::Operation::Map, nullptr, reinterpret_cast<const void *>(0x2222));
		DX12Mcp::DispatchForAudit("TRACE_CANCEL");
		const std::string traceList = DX12Mcp::DispatchForAudit("TRACE_LIST\t" + std::to_string(tid) + "\t0");
		H6Require(traceList.find("\"total\":1") != std::string::npos &&
			traceList.find("\"kind\":\"map\"") != std::string::npos &&
			traceList.find("\"stack_symbols\":[") != std::string::npos &&
			traceList.find("+0x") != std::string::npos,
			"H6f MCP TRACE_ARM filters non-matching ops and symbolizes stack frames as module+0xoffset");

		// 4f. TEXTURE_DHASH multi-slot (0,1 / 0-2) + IB-hash filter
		const std::string dhMulti = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t0,1\t0\t1\t5\t0\t0\t12345678");
		const auto dhPos = dhMulti.find("\"capture_id\":");
		H6Require(dhPos != std::string::npos && dhMulti.find("\"state\":\"searching\"") != std::string::npos,
			"H6f MCP TEXTURE_DHASH accepts multi-slot and IB-hash filter");
		const UINT64 dhId = std::strtoull(dhMulti.c_str() + dhPos + 13, nullptr, 10);
		DX12Mcp::DispatchForAudit("LIVE_CANCEL\t" + std::to_string(dhId));
		const std::string dhRange = DX12Mcp::DispatchForAudit("TEXTURE_DHASH\tdraw_indexed\t0-2\t0\t1\t5\t0\t0\tdeadbeef");
		const auto dhPos2 = dhRange.find("\"capture_id\":");
		H6Require(dhPos2 != std::string::npos && dhRange.find("\"state\":\"searching\"") != std::string::npos,
			"H6f MCP TEXTURE_DHASH accepts slot range 0-2 and IB-hash filter");
		const UINT64 dhId2 = std::strtoull(dhRange.c_str() + dhPos2 + 13, nullptr, 10);
		DX12Mcp::DispatchForAudit("LIVE_CANCEL\t" + std::to_string(dhId2));
	}

	// Restore clean global state
	DX12HuntResetSelection();
	DX12HuntSetShowOriginal(false);
	DX12OverlayStatusState::ClearNotices();
	DX12ProfilingHud::ClearCtoWarnings();
	DX12ProfilingHud::ResetModSummary();
	DX12ProfilingHud::SetMode(DX12ProfilingHud::Mode::Off);
	{
		const auto emptyIni = dir / L"empty_h6f.ini";
		WriteUtf8TextFile(emptyIni, "[Constants]\n");
		DX12ModRuntimeLoad(emptyIni.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
		DX12ModRefreshRuntimeStateAfterReload();
	}

	ctx.DumpDebugMessages();
	H6Require(ctx.debugErrorCount == 0, "H6f zero D3D12 debug layer errors");

	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 H6f Hunting, Frame Analysis, Overlay, Profiling & MCP Parity");
}

} // namespace

bool RunDx12ParityH6AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--h6a-core-vm-lock-parity") == 0) {
		TestH6aCoreVmLockParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h6b-contexts-outputs-store-parity") == 0) {
		TestH6bContextsOutputsStoreParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h6c-resources-hashing-tracking-parity") == 0) {
		TestH6cResourcesHashingTrackingParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h6d-shaders-customshader-parity") == 0) {
		TestH6dShadersCustomShaderParity(device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h6e-device-loader-ini-parity") == 0) {
		TestH6eDeviceLoaderIniParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--h6f-hunting-fa-overlay-mcp-parity") == 0) {
		TestH6fHuntingFaOverlayMcpParity(factory, device);
		return true;
	}
	return false;
}

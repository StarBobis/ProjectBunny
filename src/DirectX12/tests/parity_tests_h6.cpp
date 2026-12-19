#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12DHashGpu.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"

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

	void ExecuteAndWait()
	{
		H6CheckHr(list->Close(), "close command list");
		ID3D12CommandList *lists[] = { list.Get() };
		queue->ExecuteCommandLists(1, lists);
		++fenceValue;
		H6CheckHr(queue->Signal(fence.Get(), fenceValue), "signal fence");
		if (fence->GetCompletedValue() < fenceValue) {
			H6CheckHr(fence->SetEventOnCompletion(fenceValue, fenceEvent), "set fence event");
			H6Require(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait for fence");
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
	return false;
}

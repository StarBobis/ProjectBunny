#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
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

} // namespace

bool RunDx12ParityH6AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--h6a-core-vm-lock-parity") == 0) {
		TestH6aCoreVmLockParity(factory, device);
		return true;
	}
	return false;
}

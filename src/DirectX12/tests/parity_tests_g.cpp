#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"

#include <d3dcompiler.h>
#include <d3d11on12.h>
#include <d3d12compatibility.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void GapRequire(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL parity-gap: %s\n", message ? message : "(null)");
		throw std::runtime_error(message ? message : "parity-gap assertion failed");
	}
}

void GapCheckHr(HRESULT hr, const char *message)
{
	if (FAILED(hr)) {
		std::fprintf(stderr, "FAIL parity-gap hr=0x%08lx: %s\n",
			static_cast<unsigned long>(hr), message ? message : "(null)");
		throw std::runtime_error(message ? message : "HRESULT failure");
	}
}

class GapGpuContext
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

	explicit GapGpuContext(ID3D12Device *device)
		: nativeDevice(device)
	{
		ComPtr<ID3D12Device> raw = device;
		void *ptr = raw.Detach();
		GapRequire(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap D3D12 device");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		GapCheckHr(wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "create direct queue");
		GapCheckHr(wrappedDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
			"create command allocator");
		GapCheckHr(wrappedDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(&list)), "create command list");
		GapCheckHr(list->Close(), "close initial command list");
		GapCheckHr(wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		GapRequire(fenceEvent != nullptr, "create fence event");
	}

	~GapGpuContext()
	{
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}

	void Reset()
	{
		GapCheckHr(allocator->Reset(), "reset allocator");
		GapCheckHr(list->Reset(allocator.Get(), nullptr), "reset command list");
	}

	void SubmitAndWait()
	{
		GapCheckHr(list->Close(), "close command list");
		ID3D12CommandList *lists[] = { list.Get() };
		queue->ExecuteCommandLists(1, lists);
		WaitQueueIdle();
	}

	void WaitQueueIdle()
	{
		const UINT64 val = ++fenceValue;
		GapCheckHr(queue->Signal(fence.Get(), val), "signal fence");
		GapCheckHr(fence->SetEventOnCompletion(val, fenceEvent), "set fence event");
		GapRequire(WaitForSingleObject(fenceEvent, 15000) == WAIT_OBJECT_0, "wait fence");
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
			std::vector<BYTE> storage(len);
			auto *msg = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
			if (SUCCEEDED(infoQueue->GetMessage(i, msg, &len)) &&
				(msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR || msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
				++debugErrorCount;
				std::fprintf(stderr, "D3D12 DEBUG ERROR [%d]: %s\n", static_cast<int>(msg->ID),
					msg->pDescription ? msg->pDescription : "(null)");
			}
		}
		infoQueue->ClearStoredMessages();
	}
};

std::array<uint8_t, 4> ReadRgba8Pixel(
	GapGpuContext &ctx, ID3D12Resource *tex, D3D12_RESOURCE_STATES currentState, UINT x, UINT y)
{
	const D3D12_RESOURCE_DESC desc = tex->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT64 totalBytes = 0;
	ctx.wrappedDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);

	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC bufDesc{};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = totalBytes;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> rb;
	GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&hp, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(&rb)), "create readback buffer");

	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = tex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = currentState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
	}
	D3D12_TEXTURE_COPY_LOCATION dst{};
	dst.pResource = rb.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = fp;
	D3D12_TEXTURE_COPY_LOCATION src{};
	src.pResource = tex;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.SubresourceIndex = 0;
	ctx.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = tex;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = currentState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.SubmitAndWait();

	void *mapped = nullptr;
	GapCheckHr(rb->Map(0, nullptr, &mapped), "map readback");
	const auto *row = static_cast<const uint8_t *>(mapped) + SIZE_T(y) * fp.Footprint.RowPitch + SIZE_T(x) * 4;
	const std::array<uint8_t, 4> px{ row[0], row[1], row[2], row[3] };
	const D3D12_RANGE empty{ 0, 0 };
	rb->Unmap(0, &empty);
	return px;
}

void TestG1D3D11On12Interop(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	GapGpuContext ctx(device);

	// 1. Base-IID wrapping on device creation methods (direct root cause of D3D11On12 crash).
	{
		ComPtr<ID3D12Object> allocObj;
		GapCheckHr(ctx.wrappedDevice->CreateCommandAllocator(
			D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocObj)),
			"G1 CreateCommandAllocator as ID3D12Object");
		GapRequire(DX12Wrapper::Unwrap(allocObj.Get()) != allocObj.Get(),
			"G1 CreateCommandAllocator(ID3D12Object) must return wrapped object");

		ComPtr<ID3D12CommandAllocator> alloc;
		GapCheckHr(allocObj.As(&alloc), "G1 QI ID3D12CommandAllocator from wrapped ID3D12Object");
		GapRequire(DX12Wrapper::Unwrap(alloc.Get()) != alloc.Get(),
			"G1 QI ID3D12CommandAllocator remains wrapped");

		ComPtr<ID3D12CommandList> baseList;
		GapCheckHr(ctx.wrappedDevice->CreateCommandList(
			0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&baseList)),
			"G1 CreateCommandList as ID3D12CommandList");
		GapRequire(DX12Wrapper::Unwrap(baseList.Get()) != baseList.Get(),
			"G1 CreateCommandList(ID3D12CommandList) must return wrapped command list");

		ComPtr<ID3D12GraphicsCommandList> gfxList;
		GapCheckHr(baseList.As(&gfxList), "G1 QI ID3D12GraphicsCommandList from wrapped ID3D12CommandList");
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 4;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvHeap)),
			"G1 CreateDescriptorHeap");
		ID3D12DescriptorHeap *heaps[] = { srvHeap.Get() };
		gfxList->SetDescriptorHeaps(1, heaps);
		GapCheckHr(gfxList->Close(), "G1 close wrapped base-IID command list");

		ComPtr<ID3D12Device4> dev4;
		if (SUCCEEDED(ctx.wrappedDevice.As(&dev4))) {
			ComPtr<ID3D12CommandList> baseList1;
			GapCheckHr(dev4->CreateCommandList1(
				0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&baseList1)),
				"G1 CreateCommandList1 as ID3D12CommandList");
			GapRequire(DX12Wrapper::Unwrap(baseList1.Get()) != baseList1.Get(),
				"G1 CreateCommandList1(ID3D12CommandList) must return wrapped command list");
		}

		ComPtr<ID3D12Fence1> fence1;
		GapCheckHr(ctx.wrappedDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence1)),
			"G1 CreateFence as ID3D12Fence1");
		GapRequire(DX12Wrapper::Unwrap(fence1.Get()) != fence1.Get(),
			"G1 CreateFence(ID3D12Fence1) must return wrapped fence");

		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ComPtr<ID3D12Pageable> queuePageable;
		GapCheckHr(ctx.wrappedDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queuePageable)),
			"G1 CreateCommandQueue as ID3D12Pageable");
		GapRequire(DX12Wrapper::Unwrap(queuePageable.Get()) != queuePageable.Get(),
			"G1 CreateCommandQueue(ID3D12Pageable) must return wrapped queue");
	}

	// 2. ID3D12CompatibilityDevice wrapping + shared resource creation + reflection on wrapped resource.
	{
		ComPtr<ID3D12CompatibilityDevice> compatDev;
		const HRESULT qiHr = ctx.wrappedDevice.As(&compatDev);
		if (SUCCEEDED(qiHr) && compatDev) {
			GapRequire(DX12Wrapper::Unwrap(compatDev.Get()) != compatDev.Get(),
				"G1 ID3D12CompatibilityDevice queried from device wrapper must be wrapped");

			ComPtr<ID3D12Device> roundtripDev;
			GapCheckHr(compatDev.As(&roundtripDev), "G1 QI ID3D12Device from CompatibilityDeviceWrapper");
			GapRequire(DX12Wrapper::Unwrap(roundtripDev.Get()) != roundtripDev.Get(),
				"G1 roundtrip ID3D12Device from CompatibilityDeviceWrapper remains wrapped");

			D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rd.Width = 4;
			rd.Height = 4;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rd.SampleDesc.Count = 1;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
			D3D11_RESOURCE_FLAGS flags11{};
			flags11.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			flags11.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
			ComPtr<ID3D12Resource> sharedRes;
			const HRESULT shareHr = compatDev->CreateSharedResource(
				&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON,
				nullptr, &flags11, D3D12_COMPATIBILITY_SHARED_FLAG_NON_NT_HANDLE,
				nullptr, nullptr, IID_PPV_ARGS(&sharedRes));
			if (FAILED(shareHr))
				ctx.DumpDebugMessages();
			GapCheckHr(shareHr, "G1 CompatibilityDevice::CreateSharedResource");
			GapRequire(DX12Wrapper::Unwrap(sharedRes.Get()) != sharedRes.Get(),
				"G1 CompatibilityDevice::CreateSharedResource must return wrapped resource");

			D3D11_RESOURCE_FLAGS reflected{};
			GapCheckHr(compatDev->ReflectSharedProperties(
				sharedRes.Get(), D3D12_REFLECT_SHARED_PROPERTY_D3D11_RESOURCE_FLAGS,
				&reflected, sizeof(reflected)),
				"G1 CompatibilityDevice::ReflectSharedProperties on wrapped resource");
			GapRequire((reflected.BindFlags & D3D11_BIND_RENDER_TARGET) != 0,
				"G1 ReflectSharedProperties returned expected D3D11 bind flags");
		}
	}

	// 3. Full live D3D11On12CreateDevice + CreateWrappedResource + ClearRenderTargetView + Flush + GPU readback.
	{
		HMODULE d3d11Mod = LoadLibraryW(L"d3d11.dll");
		GapRequire(d3d11Mod != nullptr, "G1 load system d3d11.dll");
		auto create11On12 = reinterpret_cast<PFN_D3D11ON12_CREATE_DEVICE>(
			GetProcAddress(d3d11Mod, "D3D11On12CreateDevice"));
		GapRequire(create11On12 != nullptr, "G1 resolve D3D11On12CreateDevice");

		IUnknown *queues[] = { ctx.queue.Get() };
		D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
		ComPtr<ID3D11Device> dev11;
		ComPtr<ID3D11DeviceContext> ctx11;
		GapCheckHr(create11On12(
			ctx.wrappedDevice.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			levels, 2, queues, 1, 0, &dev11, &ctx11, &chosen),
			"G1 D3D11On12CreateDevice with wrapped D3D12 device and queue");

		ComPtr<ID3D11On12Device> dev11On12;
		GapCheckHr(dev11.As(&dev11On12), "G1 QI ID3D11On12Device");

		// Exercise native D3D11 resource creation on top of D3D11On12.
		D3D11_TEXTURE2D_DESC d11Desc{};
		d11Desc.Width = 4;
		d11Desc.Height = 4;
		d11Desc.MipLevels = 1;
		d11Desc.ArraySize = 1;
		d11Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d11Desc.SampleDesc.Count = 1;
		d11Desc.Usage = D3D11_USAGE_DEFAULT;
		d11Desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		ComPtr<ID3D11Texture2D> d11Tex;
		ComPtr<ID3D11RenderTargetView> d11OwnRtv;
		GapCheckHr(dev11->CreateTexture2D(&d11Desc, nullptr, &d11Tex), "G1 D3D11 CreateTexture2D on 11On12");
		GapCheckHr(dev11->CreateRenderTargetView(d11Tex.Get(), nullptr, &d11OwnRtv), "G1 D3D11 CreateRenderTargetView on own tex");
		const float ownColor[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
		ctx11->ClearRenderTargetView(d11OwnRtv.Get(), ownColor);

		// Create wrapped D3D12 RT, wrap into D3D11On12, clear via D3D11, flush, and read back in D3D12.
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = 4;
		rd.Height = 4;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rd.SampleDesc.Count = 1;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> tex12;
		GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
			nullptr, IID_PPV_ARGS(&tex12)),
			"G1 create wrapped D3D12 RT for D3D11On12");

		D3D11_RESOURCE_FLAGS wrapFlags{};
		wrapFlags.BindFlags = D3D11_BIND_RENDER_TARGET;
		ComPtr<ID3D11Resource> wrappedTex11;
		{
			// Windows d3d11on12.dll probes ReflectSharedProperties inside CreateWrappedResource
			// to detect resources originally created by D3D11; for ordinary D3D12 committed
			// resources, D3D12Core logs REFLECTSHAREDPROPERTIES_INVALIDOBJECT (916) and
			// d3d11on12 falls back to wrapFlags. Filter only that expected probe around this call.
			ComPtr<ID3D12InfoQueue> iq;
			bool pushed = false;
			if (SUCCEEDED(ctx.nativeDevice.As(&iq)) && iq) {
				D3D12_MESSAGE_ID denyId = D3D12_MESSAGE_ID_REFLECTSHAREDPROPERTIES_INVALIDOBJECT;
				D3D12_INFO_QUEUE_FILTER filter{};
				filter.DenyList.NumIDs = 1;
				filter.DenyList.pIDList = &denyId;
				pushed = SUCCEEDED(iq->PushStorageFilter(&filter));
			}
			const HRESULT wrapHr = dev11On12->CreateWrappedResource(
				tex12.Get(), &wrapFlags, D3D12_RESOURCE_STATE_RENDER_TARGET,
				D3D12_RESOURCE_STATE_COPY_SOURCE, IID_PPV_ARGS(&wrappedTex11));
			if (pushed)
				iq->PopStorageFilter();
			GapCheckHr(wrapHr, "G1 CreateWrappedResource on wrapped D3D12 resource");
		}

		ComPtr<ID3D11RenderTargetView> wrappedRtv11;
		GapCheckHr(dev11->CreateRenderTargetView(wrappedTex11.Get(), nullptr, &wrappedRtv11),
			"G1 CreateRenderTargetView on wrapped D3D11 resource");

		ID3D11Resource *acquired[] = { wrappedTex11.Get() };
		dev11On12->AcquireWrappedResources(acquired, 1);
		const float clearColor[4] = { 64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 1.0f };
		ctx11->ClearRenderTargetView(wrappedRtv11.Get(), clearColor);
		dev11On12->ReleaseWrappedResources(acquired, 1);
		ctx11->Flush();

		ctx.WaitQueueIdle();

		const auto px = ReadRgba8Pixel(ctx, tex12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, 1, 1);
		GapRequire(px[0] == 64 && px[1] == 128 && px[2] == 192 && px[3] == 255,
			"G1 D3D11On12 ClearRenderTargetView produced exact RGBA=(64,128,192,255) on D3D12 readback");

		wrappedRtv11.Reset();
		wrappedTex11.Reset();
		d11OwnRtv.Reset();
		d11Tex.Reset();
		ctx11->ClearState();
		ctx11->Flush();
		ctx.WaitQueueIdle();
		dev11On12.Reset();
		ctx11.Reset();
		dev11.Reset();
		FreeLibrary(d3d11Mod);
	}

	ctx.DumpDebugMessages();
	GapRequire(ctx.debugErrorCount == 0, "G1 zero D3D12 Debug Layer errors across D3D11On12 interop tests");
	std::puts("PASS DX12 G1 D3D11On12 interop (base-IID wrapping, ID3D12CompatibilityDevice, D3D11On12CreateDevice + GPU readback)");
}

} // namespace

bool RunDx12ParityGapAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--d3d11on12-interop") == 0) {
		TestG1D3D11On12Interop(factory, device);
		return true;
	}
	return false;
}

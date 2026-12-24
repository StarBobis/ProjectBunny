#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "Presentation/DX12DeviceWindowHooks.h"

#include <d3dcompiler.h>
#include <d3d11on12.h>
#include <d3d12compatibility.h>
#include <wrl/client.h>

#include <array>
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

std::vector<uint32_t> ReadGapBufferUints(
	GapGpuContext &ctx, ID3D12Resource *buf, D3D12_RESOURCE_STATES currentState, UINT count)
{
	const UINT64 bytes = UINT64(count) * sizeof(uint32_t);
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = bytes;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> rb;
	GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(
		&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(&rb)), "create buffer readback");

	ctx.Reset();
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = buf;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = currentState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.list->CopyBufferRegion(rb.Get(), 0, buf, 0, bytes);
	if (currentState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = buf;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = currentState;
		ctx.list->ResourceBarrier(1, &b);
	}
	ctx.SubmitAndWait();

	void *mapped = nullptr;
	GapCheckHr(rb->Map(0, nullptr, &mapped), "map buffer readback");
	std::vector<uint32_t> out(count);
	std::memcpy(out.data(), mapped, static_cast<size_t>(bytes));
	const D3D12_RANGE empty{ 0, 0 };
	rb->Unmap(0, &empty);
	return out;
}

namespace {

struct DummyG1LifetimeOwner final : ID3D12LifetimeOwner {
	ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
	{
		if (!ppv)
			return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12LifetimeOwner)) {
			*ppv = static_cast<ID3D12LifetimeOwner*>(this);
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}
	void STDMETHODCALLTYPE LifetimeStateUpdated(D3D12_LIFETIME_STATE) override {}
};

} // namespace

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

			// Regression test for Windows 11 dxgi.dll + sl.interposer.dll SwapChain creation crash:
			// dxgi.dll creates backbuffers via CreateSharedResource(..., pLifetimeTracker, ...) and immediately
			// converts its pointer to a weak ID3D12DeviceChild* (QueryInterface + Release, then Reset strong ref)
			// before calling ID3D12Device::CreateSharedHandle(weakChild, ...) and DestroyOwnedObject(weakChild).
			DummyG1LifetimeOwner dummyOwner;

			ComPtr<ID3D12Device5> dev5;
			if (SUCCEEDED(ctx.wrappedDevice.As(&dev5)) && dev5) {
				ComPtr<ID3D12LifetimeTracker> tracker;
				if (SUCCEEDED(dev5->CreateLifetimeTracker(&dummyOwner, IID_PPV_ARGS(&tracker))) && tracker) {
					GapRequire(DX12Wrapper::Unwrap(tracker.Get()) != tracker.Get(),
						"G1 CreateLifetimeTracker must return LifetimeTrackerWrapper");

					D3D11_RESOURCE_FLAGS ntFlags11{};
					ntFlags11.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
					ntFlags11.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
					ComPtr<ID3D12Resource> trackedRes;
					const HRESULT trackedHr = compatDev->CreateSharedResource(
						&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON,
						nullptr, &ntFlags11, D3D12_COMPATIBILITY_SHARED_FLAG_NONE,
						tracker.Get(), nullptr, IID_PPV_ARGS(&trackedRes));
					GapCheckHr(trackedHr, "G1 CreateSharedResource with ID3D12LifetimeTracker");

					ID3D12DeviceChild *weakChild = nullptr;
					GapCheckHr(trackedRes->QueryInterface(IID_PPV_ARGS(&weakChild)),
						"G1 QI ID3D12DeviceChild on lifetime-tracked shared resource");
					weakChild->Release(); // DXGI weak-reference drop
					trackedRes.Reset();   // DXGI local ComPtr drop — ResourceWrapper must remain alive via tracker!

					GapRequire(DX12Wrapper::Unwrap(weakChild) != weakChild,
						"G1 weak ID3D12DeviceChild* stays registered in DX12Wrapper while owned by LifetimeTracker");

					HANDLE ntHandle = nullptr;
					GapCheckHr(ctx.wrappedDevice->CreateSharedHandle(
						weakChild, nullptr, GENERIC_ALL, nullptr, &ntHandle),
						"G1 CreateSharedHandle on DXGI weak lifetime-tracked resource wrapper");
					GapRequire(ntHandle != nullptr, "G1 CreateSharedHandle returned valid NT handle");
					CloseHandle(ntHandle);

					GapCheckHr(tracker->DestroyOwnedObject(weakChild),
						"G1 LifetimeTracker::DestroyOwnedObject releases weak resource wrapper cleanly");
				}
			}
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

HWND CreateHiddenParityWindow(UINT width, UINT height)
{
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"DX12ParityDeviceTestWnd";
	RegisterClassExW(&wc);
	HWND hwnd = CreateWindowExW(
		0, wc.lpszClassName, L"DX12ParityDeviceTest", WS_OVERLAPPEDWINDOW,
		0, 0, static_cast<int>(width), static_cast<int>(height),
		nullptr, nullptr, wc.hInstance, nullptr);
	GapRequire(hwnd != nullptr, "G2 create hidden test window");
	return hwnd;
}

void TestG2DeviceControlsParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	GapGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12-g2-device-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	GapRequire(!ec, "G2 create temp dir");
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &content) {
		std::ofstream(iniPath) << content;
		GapRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"G2 reload d3dx.ini");
		DX12ModRefreshRuntimeStateAfterReload();
	};

	// Wrap factory so CreateSwapChainForHwnd / MakeWindowAssociation go through FactoryWrapper.
	ComPtr<IDXGIFactory4> wrappedFactory;
	{
		ComPtr<IDXGIFactory4> raw = factory;
		void *ptr = raw.Detach();
		GapRequire(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &ptr), "G2 wrap DXGI factory");
		wrappedFactory.Attach(static_cast<IDXGIFactory4 *>(ptr));
	}

	HWND hwnd = CreateHiddenParityWindow(128, 96);

	// 1. Parse [Device] settings + filter_refresh_rate + toggle_full_screen hotkey + depth_stencil resolution.
	reloadIni(
		"[Device]\n"
		"width = 96\n"
		"height = 72\n"
		"refresh_rate = 120\n"
		"filter_refresh_rate = 60, 120\n"
		"full_screen = 1\n"
		"allow_windowcommands = 1\n"
		"get_resolution_from = depth_stencil\n"
		"hide_cursor = 0\n"
		"upscaling = 0\n"
		"upscale_mode = 1\n"
		"cursor_upscaling_bypass = 0\n"
		"toggle_full_screen = VK_F21\n"
		"force_full_screen_on_key = VK_F22\n"
	);

	{
		const DX12DeviceSettings snap = DX12DeviceConfig::Snapshot();
		GapRequire(snap.width == 96 && snap.height == 72 && snap.refreshRate == 120,
			"G2 [Device] width/height/refresh_rate parsed");
		GapRequire(snap.fullScreen == 1 && snap.allowWindowCommands && snap.upscaleMode == 1 && !snap.cursorUpscalingBypass,
			"G2 [Device] full_screen/allow_windowcommands/upscale_mode/cursor_upscaling_bypass parsed");
		GapRequire(snap.getResolutionFrom == DX12GetResolutionFrom::DepthStencil,
			"G2 [Device] get_resolution_from = depth_stencil parsed");
		GapRequire(!DX12DeviceConfig::ShouldFilterRefreshRate(60) &&
			!DX12DeviceConfig::ShouldFilterRefreshRate(120) &&
			DX12DeviceConfig::ShouldFilterRefreshRate(75),
			"G2 [Device] filter_refresh_rate allows 60/120 and filters 75");

		// toggle_full_screen hotkey negates full_screen cleanly (1 -> -1 -> 1).
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F21; }, 10000);
		GapRequire(DX12UiActions::Consume() && DX12DeviceConfig::FullScreen() == -1,
			"G2 toggle_full_screen hotkey flipped full_screen 1 -> -1");
		DX12UiActions::PollKeyboard([](int) { return false; }, 10100);
		DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F21; }, 10200);
		GapRequire(DX12UiActions::Consume() && DX12DeviceConfig::FullScreen() == 1,
			"G2 toggle_full_screen hotkey flipped full_screen -1 -> 1");
		DX12UiActions::PollKeyboard([](int) { return false; }, 10300);

		// get_resolution_from = depth_stencil updates resolution on valid rectangular depth-stencil creation/DSV (>= 640x480).
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC dsDesc{};
		dsDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		dsDesc.Width = 800;
		dsDesc.Height = 600;
		dsDesc.DepthOrArraySize = 1;
		dsDesc.MipLevels = 1;
		dsDesc.Format = DXGI_FORMAT_D32_FLOAT;
		dsDesc.SampleDesc.Count = 1;
		dsDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		ComPtr<ID3D12Resource> dsTex;
		GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(
			&hp, D3D12_HEAP_FLAG_NONE, &dsDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
			nullptr, IID_PPV_ARGS(&dsTex)), "G2 create depth texture");
		D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "G2 create DSV heap");
		ctx.wrappedDevice->CreateDepthStencilView(dsTex.Get(), nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());
		UINT ovW = 0, ovH = 0;
		GapRequire(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 800 && ovH == 600,
			"G2 CreateDepthStencilView published 800x600 override resolution");
	}

	// 2. Forced width/height + allow_windowcommands + get_resolution_from = swap_chain on CreateSwapChainForHwnd.
	reloadIni(
		"[Device]\n"
		"width = 96\n"
		"height = 72\n"
		"allow_windowcommands = 1\n"
		"get_resolution_from = swap_chain\n"
		"upscaling = 0\n"
	);
	{
		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 64;
		scDesc.Height = 48;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

		ComPtr<IDXGISwapChain1> sc1;
		GapCheckHr(wrappedFactory->CreateSwapChainForHwnd(
			ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"G2 CreateSwapChainForHwnd with forced 96x72");
		GapCheckHr(wrappedFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES),
			"G2 MakeWindowAssociation with allow_windowcommands = 1");

		DXGI_SWAP_CHAIN_DESC1 actual{};
		GapCheckHr(sc1->GetDesc1(&actual), "G2 GetDesc1 on forced-size swapchain");
		GapRequire(actual.Width == 96 && actual.Height == 72,
			"G2 CreateSwapChainForHwnd forced real swapchain dimensions to 96x72");

		UINT ovW = 0, ovH = 0;
		GapRequire(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 64 && ovH == 48,
			"G2 get_resolution_from = swap_chain captured game's requested 64x48");

		DX12VmFrameVariablesUtils::FrameSnapshot frame;
		auto *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc1.Get()));
		GapRequire(DX12VmFrameVariablesUtils::CollectFrameSnapshot(nativeSc, &frame) &&
			frame.resWidth == 64.0 && frame.resHeight == 48.0,
			"G2 CollectFrameSnapshot applied get_resolution_from override to res_width/res_height");

		GapCheckHr(sc1->ResizeBuffers(2, 80, 60, DXGI_FORMAT_R8G8B8A8_UNORM, 0), "G2 ResizeBuffers 80x60");
		GapRequire(DX12DeviceConfig::TryGetOverrideResolution(&ovW, &ovH) && ovW == 80 && ovH == 60,
			"G2 ResizeBuffers updated get_resolution_from resolution to 80x60");
	}

	// 3. Upscaling swapchain (fake 64x48 vs real 128x96) + f_bb / r_bb / bb + special = upscaling_switch_bb + hide_cursor.
	reloadIni(
		"[Device]\n"
		"width = 128\n"
		"height = 96\n"
		"upscaling = 1\n"
		"upscale_mode = 0\n"
		"hide_cursor = 1\n"
		"cursor_upscaling_bypass = 1\n"
		"[Present]\n"
		"special = upscaling_switch_bb\n"
	);
	{
		GapRequire(DX12DeviceConfig::ExplicitBbFlipUsed() && DX12DeviceConfig::BbIsUpscalingBb(),
			"G2 special = upscaling_switch_bb armed explicit BB flip for upscaling");
		GapRequire(DX12DeviceWindowHooks::IsSetWindowPosHooked() && DX12DeviceWindowHooks::AreMouseHooksInstalled(),
			"G2 upscaling + hide_cursor installed SetWindowPos and cursor hooks on demand");

		HCURSOR arrow = LoadCursorW(nullptr, IDC_ARROW);
		::SetCursor(arrow);
		GapRequire(::GetCursor() == arrow,
			"G2 hide_cursor preserves logical cursor returned by GetCursor");

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = 64;
		scDesc.Height = 48;
		scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

		ComPtr<IDXGISwapChain1> sc1;
		GapCheckHr(wrappedFactory->CreateSwapChainForHwnd(
			ctx.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
			"G2 CreateSwapChainForHwnd with upscaling = 1");

		DXGI_SWAP_CHAIN_DESC1 reported{};
		GapCheckHr(sc1->GetDesc1(&reported), "G2 GetDesc1 on upscaling swapchain");
		GapRequire(reported.Width == 64 && reported.Height == 48,
			"G2 upscaling swapchain GetDesc1 reports game internal 64x48");

		ComPtr<ID3D12Resource> gameBb0;
		GapCheckHr(sc1->GetBuffer(0, IID_PPV_ARGS(&gameBb0)), "G2 GetBuffer(0) on upscaling swapchain");
		const D3D12_RESOURCE_DESC gameBbDesc = gameBb0->GetDesc();
		GapRequire(gameBbDesc.Width == 64 && gameBbDesc.Height == 48,
			"G2 upscaling swapchain GetBuffer(0) returns fake 64x48 texture");

		auto *nativeSc = reinterpret_cast<IDXGISwapChain *>(DX12Wrapper::Unwrap(sc1.Get()));
		DX12RuntimeState::SetActiveSwapChain(nativeSc);

		ComPtr<ID3D12Resource> realBb, fakeBb, activeBefore, activeAfter;
		GapRequire(DX12RuntimeState::AcquireCurrentBackBuffer(&realBb, DX12BackBufferSelect::Real) &&
			realBb->GetDesc().Width == 128 && realBb->GetDesc().Height == 96,
			"G2 r_bb selects real 128x96 backbuffer");
		GapRequire(DX12RuntimeState::AcquireCurrentBackBuffer(&fakeBb, DX12BackBufferSelect::Fake) &&
			fakeBb->GetDesc().Width == 64 && fakeBb->GetDesc().Height == 48,
			"G2 f_bb selects fake 64x48 backbuffer");
		GapRequire(DX12RuntimeState::AcquireCurrentBackBuffer(&activeBefore, DX12BackBufferSelect::Active) &&
			activeBefore->GetDesc().Width == 64 && activeBefore->GetDesc().Height == 48,
			"G2 bb resolves to f_bb (64x48) before special = upscaling_switch_bb");

		// Execute Present (runs [Present] containing special = upscaling_switch_bb, then resets for next frame).
		DX12PresentCall presentCall;
		DX12ModRunPresentPhase(nativeSc, presentCall, false);
		GapRequire(!DX12DeviceConfig::BbIsUpscalingBb(),
			"G2 [Present] special = upscaling_switch_bb flipped bb to real backbuffer");
		GapRequire(DX12RuntimeState::AcquireCurrentBackBuffer(&activeAfter, DX12BackBufferSelect::Active) &&
			activeAfter->GetDesc().Width == 128 && activeAfter->GetDesc().Height == 96,
			"G2 bb resolves to r_bb (128x96) after special = upscaling_switch_bb");

		// Present resets bbIsUpscalingBb back to true for the next frame.
		GapCheckHr(sc1->Present(0, 0), "G2 Present on upscaling swapchain");
		ctx.WaitQueueIdle();
		GapRequire(DX12DeviceConfig::BbIsUpscalingBb(),
			"G2 Present reset bbIsUpscalingBb for next frame");

		// ResizeBuffers resizes fake backbuffer to 48x32 while keeping real swapchain at 128x96.
		gameBb0.Reset();
		realBb.Reset();
		fakeBb.Reset();
		activeBefore.Reset();
		activeAfter.Reset();
		GapCheckHr(sc1->ResizeBuffers(2, 48, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0),
			"G2 ResizeBuffers on upscaling swapchain");
		ComPtr<ID3D12Resource> resizedGameBb, stillRealBb;
		GapCheckHr(sc1->GetBuffer(0, IID_PPV_ARGS(&resizedGameBb)), "G2 GetBuffer(0) after resize");
		GapRequire(resizedGameBb->GetDesc().Width == 48 && resizedGameBb->GetDesc().Height == 32,
			"G2 upscaling ResizeBuffers recreated fake backbuffer at 48x32");
		GapRequire(DX12RuntimeState::AcquireCurrentBackBuffer(&stillRealBb, DX12BackBufferSelect::Real) &&
			stillRealBb->GetDesc().Width == 128 && stillRealBb->GetDesc().Height == 96,
			"G2 upscaling ResizeBuffers kept real swapchain at 128x96");

		DX12RuntimeState::ClearActiveSwapChain(nativeSc);
		resizedGameBb.Reset();
		stillRealBb.Reset();
		ctx.WaitQueueIdle();
	}

	// Clean up
	reloadIni("[Constants]\n");
	DX12DeviceConfig::Reset();
	DestroyWindow(hwnd);
	ctx.DumpDebugMessages();
	GapRequire(ctx.debugErrorCount == 0, "G2 zero D3D12 Debug Layer errors across [Device] controls tests");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 G2 [Device] swapchain/window/resolution/upscaling controls parity");
}

struct GapPosVertex2D
{
	float x;
	float y;
};

struct GapPosUvVertex
{
	float x, y, z, u, v;
};

std::string HexHash16Gap(uint64_t hash)
{
	std::ostringstream oss;
	oss << std::hex << std::setfill('0') << std::setw(16) << hash;
	return oss.str();
}

std::string HexHash8Gap(uint32_t hash)
{
	std::ostringstream oss;
	oss << std::hex << std::setfill('0') << std::setw(8) << hash;
	return oss.str();
}

ComPtr<ID3DBlob> CompileGapHlsl(const char *source, const char *entry, const char *target)
{
	ComPtr<ID3DBlob> blob;
	ComPtr<ID3DBlob> err;
	const HRESULT hr = D3DCompile(
		source, std::strlen(source), nullptr, nullptr, nullptr,
		entry, target, 0, 0, &blob, &err);
	if (FAILED(hr)) {
		if (err) {
			std::fprintf(stderr, "HLSL compile error (%s): %.*s\n",
				target, static_cast<int>(err->GetBufferSize()),
				static_cast<const char *>(err->GetBufferPointer()));
		}
		GapCheckHr(hr, "CompileGapHlsl");
	}
	return blob;
}

ComPtr<ID3D12Resource> CreateGapRenderTarget(
	ID3D12Device *dev, UINT width, UINT height, D3D12_CPU_DESCRIPTOR_HANDLE rtv)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = width;
	rd.Height = height;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> tex;
	GapCheckHr(dev->CreateCommittedResource(
		&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
		nullptr, IID_PPV_ARGS(&tex)), "CreateGapRenderTarget");
	dev->CreateRenderTargetView(tex.Get(), nullptr, rtv);
	return tex;
}

ComPtr<ID3D12Resource> CreateGapDepthStencil(
	ID3D12Device *dev, UINT width, UINT height, D3D12_CPU_DESCRIPTOR_HANDLE dsv)
{
	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = width;
	rd.Height = height;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_D32_FLOAT;
	rd.SampleDesc.Count = 1;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	ComPtr<ID3D12Resource> tex;
	GapCheckHr(dev->CreateCommittedResource(
		&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
		nullptr, IID_PPV_ARGS(&tex)), "CreateGapDepthStencil");
	dev->CreateDepthStencilView(tex.Get(), nullptr, dsv);
	return tex;
}

ComPtr<ID3D12Resource> CreateGapUploadBuffer(
	ID3D12Device *dev, const void *data, UINT64 size)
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
	GapCheckHr(dev->CreateCommittedResource(
		&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
		nullptr, IID_PPV_ARGS(&buf)), "CreateGapUploadBuffer");
	void *mapped = nullptr;
	GapCheckHr(buf->Map(0, nullptr, &mapped), "map upload buffer");
	std::memcpy(mapped, data, static_cast<size_t>(size));
	buf->Unmap(0, nullptr);
	return buf;
}

void TestG3ShaderOverrideAndRenderingParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	GapGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12-g3-so-rend-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	const auto fixesDir = dir / L"ShaderFixes";
	std::error_code ec;
	std::filesystem::create_directories(fixesDir, ec);
	GapRequire(!ec, "G3 create temp dir");
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &content, bool *outWarnings = nullptr, bool *outErrors = nullptr) {
		std::ofstream(iniPath) << content;
		GapRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, outWarnings, outErrors, DX12ModLoadReason::UserReload),
			"G3 reload d3dx.ini");
		DX12ModRefreshRuntimeStateAfterReload();
	};

	// Empty root signature for simple fullscreen / indexed draws.
	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	GapCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr),
		"G3 serialize empty RS");
	ComPtr<ID3D12RootSignature> emptyRs;
	GapCheckHr(ctx.wrappedDevice->CreateRootSignature(
		0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&emptyRs)),
		"G3 create empty RS");

	const char *kVsFull =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
		"  return float4(p, 0.5, 1.0);\n"
		"}\n";
	const char *kPsRed = "float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n";
	const char *kPsBlue = "float4 main() : SV_Target { return float4(0.0, 0.0, 1.0, 1.0); }\n";
	const char *kPsGreenFix = "float4 main() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";

	ComPtr<ID3DBlob> vsFull = CompileGapHlsl(kVsFull, "main", "vs_5_0");
	ComPtr<ID3DBlob> psRed = CompileGapHlsl(kPsRed, "main", "ps_5_0");
	ComPtr<ID3DBlob> psBlue = CompileGapHlsl(kPsBlue, "main", "ps_5_0");
	const uint64_t psRedHash = DX12ModHashShaderBytecode(psRed->GetBufferPointer(), psRed->GetBufferSize());
	const uint64_t psBlueHash = DX12ModHashShaderBytecode(psBlue->GetBufferPointer(), psBlue->GetBufferSize());

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "G3 RTV heap");
	const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE rtv1{ rtv0.ptr + rtvInc };
	ComPtr<ID3D12Resource> rt0 = CreateGapRenderTarget(ctx.wrappedDevice.Get(), 16, 16, rtv0);
	ComPtr<ID3D12Resource> rt1 = CreateGapRenderTarget(ctx.wrappedDevice.Get(), 16, 16, rtv1);

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "G3 DSV heap");
	D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	ComPtr<ID3D12Resource> dsTex = CreateGapDepthStencil(ctx.wrappedDevice.Get(), 16, 16, dsv0);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = emptyRs.Get();
	psoDesc.VS = { vsFull->GetBufferPointer(), vsFull->GetBufferSize() };
	psoDesc.PS = { psRed->GetBufferPointer(), psRed->GetBufferSize() };
	psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	psoDesc.SampleMask = UINT_MAX;
	psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	psoDesc.DepthStencilState.DepthEnable = FALSE;
	psoDesc.DepthStencilState.StencilEnable = FALSE;
	psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	psoDesc.NumRenderTargets = 1;
	psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	psoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psoRed, psoBlue;
	GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoRed)), "G3 create psoRed");
	psoDesc.PS = { psBlue->GetBufferPointer(), psBlue->GetBufferSize() };
	GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&psoBlue)), "G3 create psoBlue");

	const D3D12_VIEWPORT vp16{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
	const D3D12_RECT sc16{ 0, 0, 16, 16 };
	const D3D12_RECT sc4{ 0, 0, 4, 4 };
	const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	// 1. [ShaderOverride] depth_filter = depth_active / depth_inactive
	{
		std::ofstream(fixesDir / (HexHash16Gap(psRedHash) + "-ps_replace.txt")) << kPsGreenFix;
		std::ostringstream ini;
		ini << "[Rendering]\n"
			<< "override_directory = " << fixesDir.string() << "\n"
			<< "[ShaderOverrideDepthActive]\n"
			<< "hash = " << HexHash16Gap(psRedHash) << "\n"
			<< "depth_filter = depth_active\n";
		reloadIni(ini.str());

		// Same PSO, same command list: draw to rt0 WITH DSV (fixed green), then rt1 WITHOUT DSV (original red)!
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp16);
		ctx.list->RSSetScissorRects(1, &sc16);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxWithDsv = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
		const auto pxNoDsv = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
		GapRequire(pxWithDsv[0] == 0 && pxWithDsv[1] == 255 && pxWithDsv[2] == 0,
			"G3 depth_filter=depth_active kept ShaderFix (green) when DSV bound");
		GapRequire(pxNoDsv[0] == 255 && pxNoDsv[1] == 0 && pxNoDsv[2] == 0,
			"G3 depth_filter=depth_active reverted to original shader (red) when no DSV bound");

		// Flip to depth_filter = depth_inactive
		std::ostringstream iniInactive;
		iniInactive << "[Rendering]\n"
			<< "override_directory = " << fixesDir.string() << "\n"
			<< "[ShaderOverrideDepthInactive]\n"
			<< "hash = " << HexHash16Gap(psRedHash) << "\n"
			<< "depth_filter = depth_inactive\n";
		reloadIni(iniInactive.str());

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp16);
		ctx.list->RSSetScissorRects(1, &sc16);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
		ctx.list->DrawInstanced(3, 1, 0, 0);

		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxInactWithDsv = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
		const auto pxInactNoDsv = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 8, 8);
		GapRequire(pxInactWithDsv[0] == 255 && pxInactWithDsv[1] == 0 && pxInactWithDsv[2] == 0,
			"G3 depth_filter=depth_inactive reverted to original shader (red) when DSV bound");
		GapRequire(pxInactNoDsv[0] == 0 && pxInactNoDsv[1] == 255 && pxInactNoDsv[2] == 0,
			"G3 depth_filter=depth_inactive kept ShaderFix (green) when no DSV bound");
		std::filesystem::remove(fixesDir / (HexHash16Gap(psRedHash) + "-ps_replace.txt"), ec);
	}

	// 2. [ShaderOverride] disable_scissor = 1 (including phased post path)
	{
		std::ostringstream ini;
		ini << "[Constants]\nglobal $post_ran = 0\n"
			<< "[ShaderOverrideDisableScissor]\n"
			<< "hash = " << HexHash16Gap(psRedHash) << "\n"
			<< "disable_scissor = 1\n"
			<< "post $post_ran = 7\n";
		reloadIni(ini.str());

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp16);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Draw 1: psoRed (disable_scissor=1) -> fills rt0 even at (12, 12) outside {0,0,4,4}!
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 2: psoBlue (no override) -> scissor {0,0,4,4} restored -> (2,2) blue, (12,12) black!
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->SetPipelineState(psoBlue.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxRedOut = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 12, 12);
		const auto pxBlueIn = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 2, 2);
		const auto pxBlueOut = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 12, 12);
		GapRequire(pxRedOut[0] == 255 && pxRedOut[1] == 0 && pxRedOut[2] == 0,
			"G3 [ShaderOverride] disable_scissor=1 disabled scissor clipping for overridden draw");
		GapRequire(pxBlueIn[2] == 255 && pxBlueOut[0] == 0 && pxBlueOut[1] == 0 && pxBlueOut[2] == 0,
			"G3 [ShaderOverride] disable_scissor=1 restored scissor clipping after overridden draw");
		std::unordered_map<std::wstring, double> globals;
		MigotoCommandVmUtils::CopyGlobals(&globals);
		GapRequire(globals.contains(L"$post_ran") && globals[L"$post_ran"] == 7.0,
			"G3 [ShaderOverride] disable_scissor=1 also works in phased (post) ShaderOverride path");
	}

	// 3. [Rendering] rasterizer_disable_scissor = 1 + per-shader disable_scissor = 0 override + [Logging] debug_locks
	{
		bool hasWarnings = false;
		bool hasErrors = false;
		std::ostringstream ini;
		ini << "[Logging]\ndebug_locks = 1\n"
			<< "[Rendering]\nrasterizer_disable_scissor = 1\ntrack_implicit_index_buffers = 1\n"
			<< "[ShaderOverrideReenableScissor]\n"
			<< "hash = " << HexHash16Gap(psBlueHash) << "\n"
			<< "disable_scissor = 0\n";
		reloadIni(ini.str(), &hasWarnings, &hasErrors);
		GapRequire(DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed),
			"G3 [Rendering] rasterizer_disable_scissor=1 published");
		GapRequire(DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed),
			"G3 [Rendering] track_implicit_index_buffers=1 published");
		GapRequire(DX12HotPathState::debugLocks.load(std::memory_order_relaxed),
			"G3 [Logging] debug_locks=1 published");
		GapRequire(!hasWarnings && !hasErrors, "G3 [Logging] debug_locks and [Rendering] keys produced zero warnings/errors");

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
		ctx.list->RSSetViewports(1, &vp16);
		ctx.list->RSSetScissorRects(1, &sc4);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Draw 1: psoBlue (disable_scissor=0) -> explicitly re-enables caller's {0,0,4,4} scissor!
		ctx.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
		ctx.list->SetPipelineState(psoBlue.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);

		// Draw 2: psoRed (no override) -> global rasterizer_disable_scissor=1 restored -> paints (12,12)!
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->SetPipelineState(psoRed.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto pxBlueOut = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 12, 12);
		const auto pxBlueIn = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 2, 2);
		const auto pxRedOut = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 12, 12);
		GapRequire(pxBlueIn[2] == 255 && pxBlueOut[0] == 0 && pxBlueOut[2] == 0,
			"G3 disable_scissor=0 re-enabled caller scissor even under global rasterizer_disable_scissor=1");
		GapRequire(pxRedOut[0] == 255 && pxRedOut[1] == 0 && pxRedOut[2] == 0,
			"G3 [Rendering] rasterizer_disable_scissor=1 disabled scissor clipping globally and restored after disable_scissor=0");
	}

	// 4. [Rendering] track_implicit_index_buffers = 1: single IASetIndexBuffer reused across 2 DrawIndexedInstanced calls
	{
		const char *kVsVb = "float4 main(float2 pos : POSITION) : SV_Position { return float4(pos, 0.5, 1.0); }\n";
		ComPtr<ID3DBlob> vsVb = CompileGapHlsl(kVsVb, "main", "vs_5_0");
		const D3D12_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		D3D12_GRAPHICS_PIPELINE_STATE_DESC vbPsoDesc = psoDesc;
		vbPsoDesc.VS = { vsVb->GetBufferPointer(), vsVb->GetBufferSize() };
		vbPsoDesc.PS = { psRed->GetBufferPointer(), psRed->GetBufferSize() };
		vbPsoDesc.InputLayout = { &ie, 1 };
		ComPtr<ID3D12PipelineState> psoIndexed;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&vbPsoDesc, IID_PPV_ARGS(&psoIndexed)),
			"G3 create indexed PSO");

		// Two non-overlapping triangles: left half (indices 0,1,2) and right half (indices 3,4,5).
		const GapPosVertex2D verts[6] = {
			{ -1.0f, -1.0f }, { -1.0f,  1.0f }, {  0.0f,  1.0f },
			{  0.0f, -1.0f }, {  1.0f,  1.0f }, {  1.0f, -1.0f },
		};
		const uint16_t indices[6] = { 0, 1, 2, 3, 4, 5 };
		ComPtr<ID3D12Resource> vb = CreateGapUploadBuffer(ctx.wrappedDevice.Get(), verts, sizeof(verts));
		ComPtr<ID3D12Resource> ib = CreateGapUploadBuffer(ctx.wrappedDevice.Get(), indices, sizeof(indices));
		const D3D12_VERTEX_BUFFER_VIEW vbv{ vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(GapPosVertex2D) };
		const D3D12_INDEX_BUFFER_VIEW ibv{ ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT };

		const uint32_t ibHash = DX12HashIaBufferContentView(
			ibv.BufferLocation, ibv.SizeInBytes, 0, static_cast<UINT>(ibv.Format), 0);
		GapRequire(ibHash != 0, "G3 compute IB hash");

		std::ostringstream ini;
		ini << "[Rendering]\ntrack_implicit_index_buffers = 1\n"
			<< "[ShaderOverrideIndexed]\nhash = " << HexHash16Gap(psRedHash) << "\n"
			<< "checktextureoverride = ib\n"
			<< "[TextureOverrideSkipRightHalf]\nhash = " << HexHash8Gap(ibHash) << "\n"
			<< "match_first_index = 3\nhandling = skip\n";
		reloadIni(ini.str());

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp16);
		ctx.list->RSSetScissorRects(1, &sc16);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoIndexed.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->IASetVertexBuffers(0, 1, &vbv);
		ctx.list->IASetIndexBuffer(&ibv);
		// Draw 1: first_index=0 -> draws left half red
		ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		// Draw 2: implicit IB reuse (no second IASetIndexBuffer!), first_index=3 -> skipped by TextureOverride!
		ctx.list->DrawIndexedInstanced(3, 1, 3, 0, 0);
		ctx.SubmitAndWait();

		const auto pxLeft = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 2, 4);
		const auto pxRight = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 14, 12);
		GapRequire(pxLeft[0] == 255 && pxLeft[1] == 0 && pxLeft[2] == 0,
			"G3 first indexed draw painted left triangle");
		GapRequire(pxRight[0] == 0 && pxRight[1] == 0 && pxRight[2] == 0,
			"G3 second indexed draw reusing implicit IB matched TextureOverride and skipped right triangle");
	}

	reloadIni("[Constants]\n");
	GapRequire(!DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed) &&
		!DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed) &&
		!DX12HotPathState::debugLocks.load(std::memory_order_relaxed),
		"G3 reload cleared [Rendering] and [Logging] toggles cleanly");

	ctx.DumpDebugMessages();
	GapRequire(ctx.debugErrorCount == 0, "G3 zero D3D12 Debug Layer errors across [ShaderOverride]/[Rendering] tests");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 G3 [ShaderOverride] depth_filter/disable_scissor and [Rendering]/[Logging] global keys parity");
}

void TestG4CustomShaderRemainingParity(IDXGIFactory4 *factory, ID3D12Device *device)
{
	(void)factory;
	GapGpuContext ctx(device);
	const auto dir = std::filesystem::temp_directory_path() /
		(L"dx12-g4-cs-rem-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	GapRequire(!ec, "G4 create temp dir");
	const auto iniPath = dir / L"d3dx.ini";

	auto reloadIni = [&](const std::string &content, bool *outWarnings = nullptr, bool *outErrors = nullptr) {
		std::ofstream(iniPath) << content;
		GapRequire(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, outWarnings, outErrors, DX12ModLoadReason::UserReload),
			"G4 reload d3dx.ini");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	auto writeBlob = [](const std::filesystem::path &path, ID3DBlob *blob) {
		std::ofstream out(path, std::ios::binary);
		out.write(static_cast<const char *>(blob->GetBufferPointer()),
			static_cast<std::streamsize>(blob->GetBufferSize()));
	};

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rsBlob, rsErr;
	GapCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr),
		"G4 serialize empty RS");
	ComPtr<ID3D12RootSignature> emptyRs;
	GapCheckHr(ctx.wrappedDevice->CreateRootSignature(
		0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&emptyRs)),
		"G4 create empty RS");

	// Clockwise fullscreen triangle (front-facing when FrontCounterClockwise == FALSE), z = 0.25.
	const char *kVsFront =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
		"  return float4(p[id], 0.25, 1.0);\n"
		"}\n";
	// Counter-clockwise fullscreen triangle (back-facing when FrontCounterClockwise == FALSE), z = 0.25.
	const char *kVsBack =
		"float4 main(uint id : SV_VertexID) : SV_Position {\n"
		"  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
		"  return float4(p[id], 0.25, 1.0);\n"
		"}\n";
	const char *kPsRed = "float4 main(float4 pos : SV_Position) : SV_Target { return float4(1,0,0,1); }\n";
	const char *kPsGreen = "float4 main(float4 pos : SV_Position) : SV_Target { return float4(0,1,0,1); }\n";

	ComPtr<ID3DBlob> vsFront = CompileGapHlsl(kVsFront, "main", "vs_5_0");
	ComPtr<ID3DBlob> vsBack = CompileGapHlsl(kVsBack, "main", "vs_5_0");
	ComPtr<ID3DBlob> psRed = CompileGapHlsl(kPsRed, "main", "ps_5_0");
	ComPtr<ID3DBlob> psGreen = CompileGapHlsl(kPsGreen, "main", "ps_5_0");
	const uint64_t psRedHash = DX12ModHashShaderBytecode(psRed->GetBufferPointer(), psRed->GetBufferSize());
	GapRequire(psRedHash != 0, "G4 compute psRedHash");

	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "G4 rtvHeap");
	const UINT rtvStep = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv1{ rtv0.ptr + rtvStep };

	D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)), "G4 dsvHeap");
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();

	ComPtr<ID3D12Resource> rt0 = CreateGapRenderTarget(ctx.wrappedDevice.Get(), 8, 8, rtv0);
	ComPtr<ID3D12Resource> rt1 = CreateGapRenderTarget(ctx.wrappedDevice.Get(), 8, 8, rtv1);
	ComPtr<ID3D12Resource> ds0 = CreateGapDepthStencil(ctx.wrappedDevice.Get(), 8, 8, dsv0);

	const D3D12_VIEWPORT vp8{ 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
	const D3D12_RECT sc8{ 0, 0, 8, 8 };
	const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	const float blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

	// Base PSO desc template.
	D3D12_GRAPHICS_PIPELINE_STATE_DESC baseDesc{};
	baseDesc.pRootSignature = emptyRs.Get();
	baseDesc.VS = { vsFront->GetBufferPointer(), vsFront->GetBufferSize() };
	baseDesc.PS = { psRed->GetBufferPointer(), psRed->GetBufferSize() };
	baseDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	baseDesc.SampleMask = UINT_MAX;
	baseDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	baseDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	baseDesc.RasterizerState.DepthClipEnable = TRUE;
	baseDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	baseDesc.NumRenderTargets = 1;
	baseDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	baseDesc.SampleDesc.Count = 1;

	// 1. rasterizer_state_merge = false resets caller CullMode=NONE to D3D default CullMode=BACK
	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC backDesc = baseDesc;
		backDesc.VS = { vsBack->GetBufferPointer(), vsBack->GetBufferSize() };
		backDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		ComPtr<ID3D12PipelineState> psoBackNoCull;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&backDesc, IID_PPV_ARGS(&psoBackNoCull)),
			"G4 create psoBackNoCull");

		std::ostringstream ini;
		ini << "[Constants]\nglobal $mode = 0\n"
			<< "[ShaderOverrideRsMerge]\nhash = " << HexHash16Gap(psRedHash) << "\n"
			<< "handling = skip\n"
			<< "if $mode == 0\n  run = CustomShaderRsMergeTrue\nelse\n  run = CustomShaderRsMergeFalse\nendif\n"
			<< "[CustomShaderRsMergeTrue]\nrasterizer_state_merge = true\ndepth_clip_enable = true\ndraw = from_caller\n"
			<< "[CustomShaderRsMergeFalse]\nrasterizer_state_merge = false\ndepth_clip_enable = true\ndraw = from_caller\n";
		reloadIni(ini.str());

		// mode=0: rasterizer_state_merge = true preserves caller CullMode=NONE -> back-facing triangle renders RED.
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoBackNoCull.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxTrue = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		GapRequire(pxTrue[0] == 255 && pxTrue[1] == 0 && pxTrue[2] == 0,
			"G4 rasterizer_state_merge=true preserved caller CullMode=NONE");

		// Flip $mode = 1 -> rasterizer_state_merge = false resets CullMode to BACK -> back-facing triangle culled (BLACK).
		std::string iniFalse = ini.str();
		iniFalse.replace(iniFalse.find("global $mode = 0"), 16, "global $mode = 1");
		reloadIni(iniFalse);

		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->SetPipelineState(psoBackNoCull.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxFalse = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		GapRequire(pxFalse[0] == 0 && pxFalse[1] == 0 && pxFalse[2] == 0,
			"G4 rasterizer_state_merge=false reset caller CullMode=NONE to default BACK and culled back-facing triangle");
	}

	// 2. blend_state_merge = false resets caller additive blend to default opaque replacement
	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC addDesc = baseDesc;
		addDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
		addDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
		addDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
		addDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		addDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
		addDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
		addDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
		ComPtr<ID3D12PipelineState> psoAdd;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&addDesc, IID_PPV_ARGS(&psoAdd)),
			"G4 create psoAdd");

		// blend_state_merge = true -> preserves additive blend: RED + BLUE = MAGENTA (255,0,255)
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideBlendTrue]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderBlendTrue\n"
				<< "[CustomShaderBlendTrue]\nblend_state_merge = true\nmask = all\ndraw = from_caller\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, blue, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoAdd.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 255 && px[1] == 0 && px[2] == 255,
				"G4 blend_state_merge=true preserved caller additive blend (magenta)");
		}

		// blend_state_merge = false -> resets BlendEnable to FALSE: RED overwrites BLUE -> pure RED (255,0,0)
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideBlendFalse]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderBlendFalse\n"
				<< "[CustomShaderBlendFalse]\nblend_state_merge = false\nmask = all\ndraw = from_caller\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, blue, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoAdd.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 255 && px[1] == 0 && px[2] == 0,
				"G4 blend_state_merge=false reset caller additive blend to default opaque (pure red)");
		}
	}

	// 3. depth_stencil_state_merge = false resets caller DepthFunc=GREATER to default LESS
	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC dsDesc = baseDesc;
		dsDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		dsDesc.DepthStencilState.DepthEnable = TRUE;
		dsDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		dsDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
		ComPtr<ID3D12PipelineState> psoDepthGreater;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&dsDesc, IID_PPV_ARGS(&psoDepthGreater)),
			"G4 create psoDepthGreater");

		// depth_stencil_state_merge = true: z=0.25 vs clear=0.5 fails GREATER -> stays BLACK.
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideDsTrue]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderDsTrue\n"
				<< "[CustomShaderDsTrue]\ndepth_stencil_state_merge = true\ndepth_write_mask = all\ndraw = from_caller\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoDepthGreater.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 0 && px[1] == 0 && px[2] == 0,
				"G4 depth_stencil_state_merge=true preserved caller DepthFunc=GREATER (rejected z=0.25 < 0.5)");
		}

		// depth_stencil_state_merge = false: resets DepthFunc to default LESS -> z=0.25 < 0.5 passes -> RED.
		{
			std::ostringstream ini;
			ini << "[ShaderOverrideDsFalse]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderDsFalse\n"
				<< "[CustomShaderDsFalse]\ndepth_stencil_state_merge = false\ndepth_write_mask = all\ndraw = from_caller\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoDepthGreater.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 255 && px[1] == 0 && px[2] == 0,
				"G4 depth_stencil_state_merge=false reset DepthFunc to LESS (passed z=0.25 < 0.5 -> red)");
		}
	}

	// 4. [CustomShader] flags = ... (warnings_are_errors rejects warning shader; same file with optimization_level0 succeeds)
	{
		ComPtr<ID3D12PipelineState> psoBase;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&baseDesc, IID_PPV_ARGS(&psoBase)),
			"G4 create psoBase");

		// Implicit float4->float2 truncation emits compiler warning in both FXC (X3206) and DXC.
		const auto warnPsPath = dir / L"warn_ps.hlsl";
		std::ofstream(warnPsPath) <<
			"float4 main(float4 pos : SV_Position) : SV_Target {\n"
			"  float4 v = float4(0.0, 1.0, 0.0, 1.0);\n"
			"  float2 t = v;\n"
			"  return float4(t.x, t.y, 0.0, 1.0);\n"
			"}\n";

		// 4a: flags = warnings_are_errors -> compile fails -> custom draw skipped -> rt0 stays BLACK.
		{
			bool hasWarnings = false;
			std::ostringstream ini;
			ini << "[ShaderOverrideFlagErr]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderWarnErr\n"
				<< "[CustomShaderWarnErr]\nscope = caller\nps = warn_ps.hlsl\n"
				<< "flags = warnings_are_errors\ndraw = from_caller\n";
			reloadIni(ini.str(), &hasWarnings);
			GapRequire(!hasWarnings, "G4 flags=warnings_are_errors parsed without INI warnings");

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoBase.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 0 && px[1] == 0 && px[2] == 0,
				"G4 flags=warnings_are_errors rejected shader with implicit truncation warning");
		}

		// 4b: SAME warn_ps.hlsl with flags = optimization_level0 pack_matrix_row_major all_resources_bound
		// -> distinct CacheKey -> compiles and renders GREEN!
		{
			bool hasWarnings = false;
			std::ostringstream ini;
			ini << "[ShaderOverrideFlagOk]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderWarnOk\n"
				<< "[CustomShaderWarnOk]\nscope = caller\nps = warn_ps.hlsl\n"
				<< "flags = optimization_level0 pack_matrix_row_major all_resources_bound\n"
				<< "draw = from_caller\n";
			reloadIni(ini.str(), &hasWarnings);
			GapRequire(!hasWarnings, "G4 multi-token flags parsed without INI warnings");

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoBase.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();
			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 0 && px[1] == 255 && px[2] == 0,
				"G4 same HLSL file with flags=optimization_level0 compiled under separate cache key and rendered green");

			// Also verify SM6 DXC flag forwarding (-WX failure vs -res-may-alias -all-resources-bound -O0 success).
			std::wstring dxcErr;
			const auto sm6WarnErr = Bunny::DX12CustomShaderCompile::CompileStage(
				warnPsPath.wstring(), 4, &dxcErr, Bunny::DX12CustomShaderCompileFlags::WarningsAreErrors);
			GapRequire(!sm6WarnErr, "G4 DXC SM6 flags=warnings_are_errors (-WX) rejected warning shader");
			const auto sm6Ok = Bunny::DX12CustomShaderCompile::CompileStage(
				warnPsPath.wstring(), 4, &dxcErr,
				Bunny::DX12CustomShaderCompileFlags::OptimizationLevel0 |
				Bunny::DX12CustomShaderCompileFlags::PackMatrixRowMajor |
				Bunny::DX12CustomShaderCompileFlags::ResourcesMayAlias |
				Bunny::DX12CustomShaderCompileFlags::AllResourcesBound);
			GapRequire(static_cast<bool>(sm6Ok),
				"G4 DXC SM6 flags=(-O0 -Zpr -res-may-alias -all-resources-bound) compiled under separate cache key");
		}

		// 4c: Invalid flag token reports INI warning cleanly; optimization_level1 (bit 0) parses cleanly.
		{
			bool hasWarnings = false;
			reloadIni("[CustomShaderBadFlag]\nflags = invalid_flag_token_xyz\n", &hasWarnings);
			GapRequire(hasWarnings, "G4 unrecognized flags token produced INI warning");
			hasWarnings = false;
			reloadIni("[CustomShaderOpt1]\nflags = optimization_level1\n", &hasWarnings);
			GapRequire(!hasWarnings, "G4 flags=optimization_level1 parsed cleanly without warnings");
		}
	}

	// 5. [CustomShader] so_stride = 32 + so_rasterized_stream = no_rasterized_stream and 0
	{
		ComPtr<ID3D12PipelineState> psoBase;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&baseDesc, IID_PPV_ARGS(&psoBase)),
			"G4 create psoBase for SO");

		ComPtr<ID3DBlob> soVs = CompileGapHlsl(
			"struct V { float4 pos : SV_Position; float4 data : TEXCOORD0; };\n"
			"V main(uint id : SV_VertexID) {\n"
			"  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
			"  V o; o.pos = float4(p[id], 0.5, 1.0);\n"
			"  o.data = float4(10.0 + id, 20.0 + id, 30.0 + id, 40.0 + id);\n"
			"  return o;\n"
			"}\n", "main", "vs_5_0");
		writeBlob(dir / L"g4_so_vs.cso", soVs.Get());
		writeBlob(dir / L"g4_ps_green.cso", psGreen.Get());

		// 5a: so_stride = 32 + so_rasterized_stream = no_rasterized_stream (even with ps = g4_ps_green.cso!)
		{
			std::ostringstream ini;
			ini << "[ResourceG4SoNoRaster]\ntype = RWBuffer\nformat = R32_FLOAT\narray = 24\n"
				<< "[ShaderOverrideSoNoRaster]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderG4SoNoRaster\n"
				<< "[CustomShaderG4SoNoRaster]\nvs = g4_so_vs.cso\nps = g4_ps_green.cso\n"
				<< "so_decl = 0:TEXCOORD0.xyzw\nso_stride = 32\nso_rasterized_stream = no_rasterized_stream\n"
				<< "so0 = ResourceG4SoNoRaster\ndraw = 3, 0\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoBase.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();

			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 0 && px[1] == 0 && px[2] == 0,
				"G4 so_rasterized_stream=no_rasterized_stream disabled pixel rasterization even with ps specified");

			ComPtr<ID3D12Resource> soBuf, soCounter;
			UINT64 soBytes = 0;
			D3D12_RESOURCE_STATES soState = D3D12_RESOURCE_STATE_COMMON;
			GapRequire(DX12EnsureNamedStreamOutputBuffer(ctx.wrappedDevice.Get(), L"ResourceG4SoNoRaster",
				soBuf, soCounter, soBytes, soState) && soBuf, "G4 acquire ResourceG4SoNoRaster");
			const auto words = ReadGapBufferUints(ctx, soBuf.Get(), soState, 20);
			auto asFloat = [&](size_t idx) {
				float f = 0.0f;
				std::memcpy(&f, &words[idx], sizeof(float));
				return f;
			};
			GapRequire(asFloat(0) == 10.0f && asFloat(3) == 40.0f &&
				words[4] == 0 && words[7] == 0 &&
				asFloat(8) == 11.0f && asFloat(11) == 41.0f &&
				asFloat(16) == 12.0f && asFloat(19) == 42.0f,
				"G4 so_stride=32 wrote vertices at 32-byte stride with zeroed 16-byte padding");
		}

		// 5b: so_stride = 32 + so_rasterized_stream = 0 -> BOTH 32-byte SO output AND green rasterization!
		{
			std::ostringstream ini;
			ini << "[ResourceG4SoRaster0]\ntype = RWBuffer\nformat = R32_FLOAT\narray = 24\n"
				<< "[ShaderOverrideSoRaster0]\nhash = " << HexHash16Gap(psRedHash) << "\n"
				<< "handling = skip\nrun = CustomShaderG4SoRaster0\n"
				<< "[CustomShaderG4SoRaster0]\nvs = g4_so_vs.cso\nps = g4_ps_green.cso\n"
				<< "so_decl = 0:TEXCOORD0.xyzw\nso_stride = 32\nso_rasterized_stream = 0\n"
				<< "so0 = ResourceG4SoRaster0\ndraw = 3, 0\n";
			reloadIni(ini.str());

			ctx.Reset();
			ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
			ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->SetPipelineState(psoBase.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.SubmitAndWait();

			const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			GapRequire(px[0] == 0 && px[1] == 255 && px[2] == 0,
				"G4 so_rasterized_stream=0 rasterized green pixels alongside stream output");

			ComPtr<ID3D12Resource> soBuf, soCounter;
			UINT64 soBytes = 0;
			D3D12_RESOURCE_STATES soState = D3D12_RESOURCE_STATE_COMMON;
			GapRequire(DX12EnsureNamedStreamOutputBuffer(ctx.wrappedDevice.Get(), L"ResourceG4SoRaster0",
				soBuf, soCounter, soBytes, soState) && soBuf, "G4 acquire ResourceG4SoRaster0");
			const auto words = ReadGapBufferUints(ctx, soBuf.Get(), soState, 20);
			auto asFloat = [&](size_t idx) {
				float f = 0.0f;
				std::memcpy(&f, &words[idx], sizeof(float));
				return f;
			};
			GapRequire(asFloat(0) == 10.0f && asFloat(3) == 40.0f &&
				words[4] == 0 && words[7] == 0 &&
				asFloat(8) == 11.0f && asFloat(11) == 41.0f &&
				asFloat(16) == 12.0f && asFloat(19) == 42.0f,
				"G4 so_stride=32 + so_rasterized_stream=0 captured exact 32-byte-strided GPU vertices");
		}
	}

	// 6. OMSetRenderTargets defer = end_render_pass + copy_desc o0 + deferred o0 capture + inline composite
	{
		const uint64_t psGreenHash = DX12ModHashShaderBytecode(psGreen->GetBufferPointer(), psGreen->GetBufferSize());
		GapRequire(psGreenHash != 0 && psGreenHash != psRedHash, "G4 compute psGreenHash");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC greenDesc = baseDesc;
		greenDesc.PS = { psGreen->GetBufferPointer(), psGreen->GetBufferSize() };
		greenDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		greenDesc.DepthStencilState.DepthEnable = TRUE;
		greenDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		greenDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
		ComPtr<ID3D12PipelineState> psoGreenDepth;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&greenDesc, IID_PPV_ARGS(&psoGreenDepth)),
			"G4 create psoGreenDepth");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC redDesc = greenDesc;
		redDesc.PS = { psRed->GetBufferPointer(), psRed->GetBufferSize() };
		ComPtr<ID3D12PipelineState> psoRedDepth;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&redDesc, IID_PPV_ARGS(&psoRedDepth)),
			"G4 create psoRedDepth");

		{
			std::ofstream(dir / L"g4_ttl_comp_vs.hlsl")
				<< "float4 main(uint id : SV_VertexID) : SV_Position {\n"
				   "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
				   "  return float4(p, 0.0, 1.0);\n"
				   "}\n";
			std::ofstream(dir / L"g4_ttl_comp_ps.hlsl")
				<< "Texture2D<float4> ColorTex : register(t0);\n"
				   "cbuffer Params : register(b0) { float4 P; };\n"
				   "float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
				   "  float4 c = ColorTex.Load(int3(int2(pos.xy), 0));\n"
				   "  return float4(c.rgb, saturate(P.x));\n"
				   "}\n";
		}

		std::ostringstream ini;
		ini << "[ResourceG4TtlColor]\nbind_flags = render_target\nformat = DXGI_FORMAT_R8G8B8A8_UNORM\n"
			<< "[ShaderOverrideDeferTtl]\nhash = " << HexHash16Gap(psGreenHash) << "\n"
			<< "handling = skip\n"
			<< "if ResourceG4TtlColor->width != o0->width || ResourceG4TtlColor->height != o0->height\n"
			<< "  ResourceG4TtlColor = copy_desc o0\n"
			<< "endif\n"
			<< "run = CustomShaderG4CaptureColor\n"
			<< "run = CustomShaderG4Composite\n"
			<< "[CustomShaderG4CaptureColor]\nscope = caller\ndefer = end_render_pass\n"
			<< "depth_write_mask = zero\nblend[0] = disable\n"
			<< "o0 = ResourceG4TtlColor\nclear = ResourceG4TtlColor 0 0 0 0\n"
			<< "draw = from_caller\no0 = default\n"
			<< "[CustomShaderG4Composite]\nscope = inline\ndefer = end_render_pass\n"
			<< "vs = g4_ttl_comp_vs.hlsl\nps = g4_ttl_comp_ps.hlsl\n"
			<< "blend[0] = add src_alpha inv_src_alpha\nalpha[0] = add one inv_src_alpha\n"
			<< "depth_enable = false\ncull = none\ntopology = triangle_list\n"
			<< "root_const[0] = 0.5\nps-t0 = ref ResourceG4TtlColor\ndraw = 3, 0\n";
		bool hasWarnings = false;
		reloadIni(ini.str(), &hasWarnings);
		GapRequire(!hasWarnings, "G4 OMSetRenderTargets defer=end_render_pass TTL pipeline parsed without warnings");

		// Draw 1 (GREEN, z=0.25) is submitted BEFORE Draw 2 (opaque RED, z=0.25) in an OMSetRenderTargets pass.
		// Because Draw 1's capture + inline composite are deferred to end_render_pass, Draw 2 draws opaque RED first
		// and writes depth=0.25, then Draw 1 passes depth<=0.25 and composites 50% GREEN over RED -> (127..128, 127..128, 0).
		ctx.Reset();
		const float zeroClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		ctx.list->ClearRenderTargetView(rtv0, zeroClear, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoGreenDepth.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoRedDepth.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();

		const auto px = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		ctx.DumpDebugMessages();
		if (!(px[0] >= 126 && px[0] <= 129 && px[1] >= 126 && px[1] <= 129 && px[2] == 0 && px[3] == 255)) {
			std::fprintf(stderr, "G4 Section 6 px=(%u,%u,%u,%u) debugErr=%llu\n",
				px[0], px[1], px[2], px[3], static_cast<unsigned long long>(ctx.debugErrorCount));
		}
		GapRequire(px[0] >= 126 && px[0] <= 129 && px[1] >= 126 && px[1] <= 129 && px[2] == 0 && px[3] == 255,
			"G4 OMSetRenderTargets defer=end_render_pass replayed offscreen capture + inline composite after later opaque draw");

		// 6b. ClearState mid-recording must flush pending deferred OM draws instead of dropping them.
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, zeroClear, 0, nullptr);
		ctx.list->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, &dsv0);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoGreenDepth.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->SetPipelineState(psoRedDepth.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.list->ClearState(nullptr);
		ctx.SubmitAndWait();
		const auto pxClearState = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		ctx.DumpDebugMessages();
		GapRequire(pxClearState[0] >= 126 && pxClearState[0] <= 129 && pxClearState[1] >= 126 && pxClearState[1] <= 129 &&
			pxClearState[2] == 0 && pxClearState[3] == 255,
			"G4 ClearState flushes pending deferred OMSetRenderTargets draws instead of dropping them");

		// 6c. BeginRenderPass / EndRenderPass with scope=inline + defer=end_render_pass must not call OMSetRenderTargets inside the pass.
		ComPtr<ID3D12GraphicsCommandList4> list4;
		if (SUCCEEDED(ctx.list->QueryInterface(IID_PPV_ARGS(&list4))) && list4) {
			{
				std::ofstream(dir / L"g4_ttl_rp_ps.hlsl")
					<< "cbuffer Params : register(b0) { float4 P; };\n"
					   "float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
					   "  return float4(0.0, 1.0, 0.0, saturate(P.x));\n"
					   "}\n";
			}
			std::ostringstream rpIni;
			rpIni << "[ShaderOverrideRpInline]\nhash = " << HexHash16Gap(psGreenHash) << "\n"
				<< "handling = skip\n"
				<< "run = CustomShaderG4RpComposite\n"
				<< "[CustomShaderG4RpComposite]\nscope = inline\ndefer = end_render_pass\n"
				<< "vs = g4_ttl_comp_vs.hlsl\nps = g4_ttl_rp_ps.hlsl\n"
				<< "blend[0] = add src_alpha inv_src_alpha\nalpha[0] = add one inv_src_alpha\n"
				<< "depth_enable = false\ncull = none\ntopology = triangle_list\n"
				<< "root_const[0] = 0.5\ndraw = 3, 0\n";
			bool rpWarnings = false;
			reloadIni(rpIni.str(), &rpWarnings);
			GapRequire(!rpWarnings, "G4 RenderPass inline defer=end_render_pass parsed without warnings");

			ctx.Reset();
			D3D12_RENDER_PASS_RENDER_TARGET_DESC rpRt{};
			rpRt.cpuDescriptor = rtv0;
			rpRt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rpRt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rpRt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
			D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rpDs{};
			rpDs.cpuDescriptor = dsv0;
			rpDs.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rpDs.DepthBeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_D32_FLOAT;
			rpDs.DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth = 1.0f;
			rpDs.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
			rpDs.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
			rpDs.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
			list4->BeginRenderPass(1, &rpRt, &rpDs, D3D12_RENDER_PASS_FLAG_NONE);
			ctx.list->RSSetViewports(1, &vp8);
			ctx.list->RSSetScissorRects(1, &sc8);
			ctx.list->SetGraphicsRootSignature(emptyRs.Get());
			ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx.list->SetPipelineState(psoGreenDepth.Get());
			ctx.list->DrawInstanced(3, 1, 0, 0);
			ctx.list->SetPipelineState(psoRedDepth.Get());
			ctx.list->DrawInstanced(3, 1, 0, 0);
			list4->EndRenderPass();
			ctx.SubmitAndWait();
			const auto pxRp = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			ctx.DumpDebugMessages();
			GapRequire(pxRp[0] >= 126 && pxRp[0] <= 129 && pxRp[1] >= 126 && pxRp[1] <= 129 &&
				pxRp[2] == 0 && pxRp[3] == 255,
				"G4 BeginRenderPass/EndRenderPass inline composite deferred cleanly without OMSetRenderTargets errors");
		}
	}

	// 7. Caller-scoped custom HLSL PS input signature auto-adaptation across heterogeneous SM6 VS output layouts
	//    (VS A: TEXCOORD0 float4 at Reg 0 + SV_Position at Reg 1; VS B: SV_Position at Reg 0 + TEXCOORD0 float2 at Reg 1)
	{
		const auto vsAPath = dir / L"g4_vs_uv_first.hlsl";
		const auto vsBPath = dir / L"g4_vs_pos_first_uv2.hlsl";
		const auto psGameAPath = dir / L"g4_ps_game_a.hlsl";
		const auto psGameBPath = dir / L"g4_ps_game_b.hlsl";
		const auto psCustomPath = dir / L"g4_ps_custom_uv.hlsl";

		std::ofstream(vsAPath)
			<< "struct Out { float4 uv : TEXCOORD0; float4 pos : SV_Position; };\n"
			   "Out main(uint id : SV_VertexID) {\n"
			   "  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
			   "  Out o; o.uv = float4(0.25, 0.75, 0.0, 1.0); o.pos = float4(p[id], 0.25, 1.0); return o;\n"
			   "}\n";
		std::ofstream(vsBPath)
			<< "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
			   "Out main(uint id : SV_VertexID) {\n"
			   "  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
			   "  Out o; o.pos = float4(p[id], 0.25, 1.0); o.uv = float2(0.75, 0.25); return o;\n"
			   "}\n";
		std::ofstream(psGameAPath)
			<< "float4 main(float4 uv : TEXCOORD0, float4 pos : SV_Position) : SV_Target0 { return float4(1,0,0,1); }\n";
		std::ofstream(psGameBPath)
			<< "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return float4(0,0,1,1); }\n";
		std::ofstream(psCustomPath)
			<< "float4 main(float4 uv0 : TEXCOORD0) : SV_Target0 { return float4(uv0.x, uv0.y, 0.5, 1.0); }\n";

		std::wstring err;
		auto vsA = Bunny::DX12CustomShaderCompile::CompileStage(vsAPath.wstring(), 0, &err);
		auto vsB = Bunny::DX12CustomShaderCompile::CompileStage(vsBPath.wstring(), 0, &err);
		auto psGA = Bunny::DX12CustomShaderCompile::CompileStage(psGameAPath.wstring(), 4, &err);
		auto psGB = Bunny::DX12CustomShaderCompile::CompileStage(psGameBPath.wstring(), 4, &err);
		GapRequire(static_cast<bool>(vsA) && static_cast<bool>(vsB) && static_cast<bool>(psGA) && static_cast<bool>(psGB),
			"G4 Section 7 compile SM6 VS/PS variants");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC descA = baseDesc;
		descA.VS = { vsA.data, vsA.size };
		descA.PS = { psGA.data, psGA.size };
		ComPtr<ID3D12PipelineState> psoA;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&descA, IID_PPV_ARGS(&psoA)), "G4 create SM6 psoA");

		D3D12_GRAPHICS_PIPELINE_STATE_DESC descB = baseDesc;
		descB.VS = { vsB.data, vsB.size };
		descB.PS = { psGB.data, psGB.size };
		ComPtr<ID3D12PipelineState> psoB;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&descB, IID_PPV_ARGS(&psoB)), "G4 create SM6 psoB");

		const uint64_t hashGA = DX12ModHashShaderBytecode(psGA.data, psGA.size);
		const uint64_t hashGB = DX12ModHashShaderBytecode(psGB.data, psGB.size);

		std::ostringstream ini;
		ini << "[ShaderOverrideAdaptA]\nhash = " << HexHash16Gap(hashGA) << "\nhandling = skip\nrun = CustomShaderAdaptUv\n"
			<< "[ShaderOverrideAdaptB]\nhash = " << HexHash16Gap(hashGB) << "\nhandling = skip\nrun = CustomShaderAdaptUv\n"
			<< "[CustomShaderAdaptUv]\nscope = caller\nps = g4_ps_custom_uv.hlsl\ndraw = from_caller\n";
		bool hasWarnings = false;
		reloadIni(ini.str(), &hasWarnings);
		GapRequire(!hasWarnings, "G4 Section 7 INI parsed without warnings");

		// Draw with psoA (TEXCOORD0 at Reg 0 -> (64, 191, 128))
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoA.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxA = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		GapRequire(pxA[0] >= 62 && pxA[0] <= 66 && pxA[1] >= 189 && pxA[1] <= 193 && pxA[2] >= 126 && pxA[2] <= 129,
			"G4 Section 7 direct Reg0 TEXCOORD0 caller PS rendered expected UV color");

		// Draw with psoB (SV_Position at Reg 0, float2 TEXCOORD0 at Reg 1 -> auto-adapted to (191, 64, 128)!)
		ctx.Reset();
		ctx.list->ClearRenderTargetView(rtv0, black, 0, nullptr);
		ctx.list->OMSetRenderTargets(1, &rtv0, FALSE, nullptr);
		ctx.list->RSSetViewports(1, &vp8);
		ctx.list->RSSetScissorRects(1, &sc8);
		ctx.list->SetGraphicsRootSignature(emptyRs.Get());
		ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx.list->SetPipelineState(psoB.Get());
		ctx.list->DrawInstanced(3, 1, 0, 0);
		ctx.SubmitAndWait();
		const auto pxB = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
		GapRequire(pxB[0] >= 189 && pxB[0] <= 193 && pxB[1] >= 62 && pxB[1] <= 66 && pxB[2] >= 126 && pxB[2] <= 129,
			"G4 Section 7 auto-adapted caller PS to SV_Position@Reg0 + float2 TEXCOORD0@Reg1 VS without 0x80070057");
	}

	// 8. Multi-submesh RabbitFX (FXMap cutout depth/color + offscreen Glowmap capture + inline GlowComposite)
	//    across 3 indexed submeshes in a single draw override with dynamic ps-t3 table swapping and Reversed-Z MRT.
	{
		// Root signature with 8 SRVs (t0..t7) in table 0
		D3D12_DESCRIPTOR_RANGE srvRange{};
		srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		srvRange.NumDescriptors = 8;
		srvRange.BaseShaderRegister = 0;
		D3D12_ROOT_PARAMETER rp{};
		rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rp.DescriptorTable = { 1, &srvRange };
		rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsDesc{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		ComPtr<ID3DBlob> rsBlob, rsErr;
		GapCheckHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr), "G4 S8 serialize RS");
		ComPtr<ID3D12RootSignature> srvRs;
		GapCheckHr(ctx.wrappedDevice->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&srvRs)),
			"G4 S8 create srvRs");

		const auto vsPath = dir / L"g4_rfx_vs.hlsl";
		const auto psGamePath = dir / L"g4_rfx_game_ps.hlsl";
		const auto psCutPath = dir / L"g4_rfx_cut_ps.hlsl";
		const auto psGlowCapPath = dir / L"g4_rfx_glow_cap_ps.hlsl";
		const auto vsCompPath = dir / L"g4_rfx_comp_vs.hlsl";
		const auto psGlowCompPath = dir / L"g4_rfx_glow_comp_ps.hlsl";

		std::ofstream(vsPath)
			<< "struct Out { float4 pos : SV_Position; float4 uv : TEXCOORD0; };\n"
			   "Out main(float3 p : POSITION, float2 uv : TEXCOORD0) {\n"
			   "  Out o; o.pos = float4(p, 1.0); o.uv = float4(uv, 0.0, 1.0); return o;\n"
			   "}\n";
		std::ofstream(psGamePath)
			<< "Texture2D<float4> Diff : register(t3);\n"
			   "struct PsOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
			   "PsOut main(float4 pos : SV_Position, float4 uv : TEXCOORD0) {\n"
			   "  PsOut o; o.c0 = Diff.Load(int3(0,0,0)); o.c1 = float4(0,1,0,1); return o;\n"
			   "}\n";
		std::ofstream(psCutPath)
			<< "Texture2D<float4> MaskTex : register(t3);\n"
			   "float4 main(float4 uv0 : TEXCOORD0) : SV_Target0 {\n"
			   "  if (MaskTex.Load(int3(0,0,0)).a < 0.5) discard;\n"
			   "  return float4(0,0,0,0);\n"
			   "}\n";
		std::ofstream(psGlowCapPath)
			<< "Texture2D<float4> GlowTex : register(t3);\n"
			   "float4 main(float4 uv0 : TEXCOORD0) : SV_Target0 {\n"
			   "  return GlowTex.Load(int3(0,0,0));\n"
			   "}\n";
		std::ofstream(vsCompPath)
			<< "float4 main(uint id : SV_VertexID) : SV_Position {\n"
			   "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);\n"
			   "  return float4(p, 0.0, 1.0);\n"
			   "}\n";
		std::ofstream(psGlowCompPath)
			<< "Texture2D<float4> GlowTex : register(t0);\n"
			   "cbuffer Params : register(b0) { float4 P; };\n"
			   "float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
			   "  float4 g = GlowTex.Load(int3(int2(pos.xy), 0));\n"
			   "  if (g.a <= 0.001) discard;\n"
			   "  return float4(g.rgb * P.x * g.a, g.a * P.y);\n"
			   "}\n";

		std::wstring err;
		auto vsBin = Bunny::DX12CustomShaderCompile::CompileStage(vsPath.wstring(), 0, &err);
		auto psBin = Bunny::DX12CustomShaderCompile::CompileStage(psGamePath.wstring(), 4, &err);
		GapRequire(static_cast<bool>(vsBin) && static_cast<bool>(psBin), "G4 S8 compile SM6 game VS/PS");

		D3D12_INPUT_ELEMENT_DESC elems[2]{};
		elems[0] = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		elems[1] = { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };

		// Create 2nd MRT (rt1) to mirror ZZZ's multi-RT G-Buffer
		D3D12_HEAP_PROPERTIES hpDef{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC rt1Desc{};
		rt1Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rt1Desc.Width = 8;
		rt1Desc.Height = 8;
		rt1Desc.DepthOrArraySize = 1;
		rt1Desc.MipLevels = 1;
		rt1Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		rt1Desc.SampleDesc.Count = 1;
		rt1Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> rt1;
		GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &rt1Desc,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1)), "G4 S8 create rt1");

		D3D12_DESCRIPTOR_HEAP_DESC rtvHeap2Desc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap2;
		GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&rtvHeap2Desc, IID_PPV_ARGS(&rtvHeap2)), "G4 S8 create rtvHeap2");
		const UINT rtvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {
			rtvHeap2->GetCPUDescriptorHandleForHeapStart(),
			{ rtvHeap2->GetCPUDescriptorHandleForHeapStart().ptr + rtvInc }
		};
		ctx.wrappedDevice->CreateRenderTargetView(rt0.Get(), nullptr, rtvs[0]);
		ctx.wrappedDevice->CreateRenderTargetView(rt1.Get(), nullptr, rtvs[1]);

		D3D12_GRAPHICS_PIPELINE_STATE_DESC rfxGameDesc = baseDesc;
		rfxGameDesc.pRootSignature = srvRs.Get();
		rfxGameDesc.InputLayout = { elems, 2 };
		rfxGameDesc.VS = { vsBin.data, vsBin.size };
		rfxGameDesc.PS = { psBin.data, psBin.size };
		rfxGameDesc.NumRenderTargets = 2;
		rfxGameDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		rfxGameDesc.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
		rfxGameDesc.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		rfxGameDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		rfxGameDesc.DepthStencilState.DepthEnable = TRUE;
		rfxGameDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		rfxGameDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
		ComPtr<ID3D12PipelineState> psoRfxGame;
		GapCheckHr(ctx.wrappedDevice->CreateGraphicsPipelineState(&rfxGameDesc, IID_PPV_ARGS(&psoRfxGame)), "G4 S8 create psoRfxGame");

		// VB + IB with 3 non-overlapping quads/triangles across x:
		// Submesh 0 (idx 0..2): left column x in [-1.0, -0.33] (covers pixel x=1, y=4)
		// Submesh 1 (idx 3..5): mid column  x in [-0.33, 0.33] (covers pixel x=4, y=4)
		// Submesh 2 (idx 6..8): right col   x in [ 0.33, 1.0]  (covers pixel x=6, y=4)
		const GapPosUvVertex verts[9] = {
			{ -1.0f, -1.0f, 0.8f, 0.1f, 0.5f }, { -1.0f, 3.0f, 0.8f, 0.1f, 0.5f }, { -0.2f, -1.0f, 0.8f, 0.1f, 0.5f },
			{ -0.3f, -1.0f, 0.8f, 0.5f, 0.5f }, { -0.3f, 3.0f, 0.8f, 0.5f, 0.5f }, {  0.5f, -1.0f, 0.8f, 0.5f, 0.5f },
			{  0.3f, -1.0f, 0.8f, 0.9f, 0.5f }, {  0.3f, 3.0f, 0.8f, 0.9f, 0.5f }, {  1.5f, -1.0f, 0.8f, 0.9f, 0.5f },
		};
		const uint32_t indices[9] = { 0, 1, 2, 3, 4, 5, 6, 7, 8 };

		D3D12_HEAP_PROPERTIES hpUp{ D3D12_HEAP_TYPE_UPLOAD };
		auto makeUploadBuf = [&](const void *src, UINT bytes) {
			D3D12_RESOURCE_DESC bd{};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = bytes;
			bd.Height = 1;
			bd.DepthOrArraySize = 1;
			bd.MipLevels = 1;
			bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> b;
			GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &bd,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b)), "G4 S8 upload buf");
			void *p = nullptr;
			GapCheckHr(b->Map(0, nullptr, &p), "G4 S8 map buf");
			std::memcpy(p, src, bytes);
			b->Unmap(0, nullptr);
			return b;
		};
		auto vb = makeUploadBuf(verts, sizeof(verts));
		auto ib = makeUploadBuf(indices, sizeof(indices));

		// Write 1x1 uncompressed DDS textures on disk for Diffuse (blue: 0,0,200,255), FXMask (opaque white), Glow (0,50,0,0 -> zero alpha like 4.dds!)
		auto write1x1RgbaDds = [&](const std::filesystem::path &p, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
			uint32_t hdr[32]{};
			hdr[0] = 0x20534444; // 'DDS '
			hdr[1] = 124;
			hdr[2] = 0x1 | 0x2 | 0x4 | 0x1000;
			hdr[3] = 1; // height
			hdr[4] = 1; // width
			hdr[5] = 4; // pitch
			hdr[7] = 1; // mips
			hdr[19] = 32; // ddspf.size
			hdr[20] = 0x41; // DDPF_RGB | DDPF_ALPHAPIXELS
			hdr[22] = 32;
			hdr[23] = 0x000000ff;
			hdr[24] = 0x0000ff00;
			hdr[25] = 0x00ff0000;
			hdr[26] = 0xff000000;
			hdr[27] = 0x1000;
			std::ofstream f(p, std::ios::binary);
			f.write(reinterpret_cast<const char *>(hdr), sizeof(hdr));
			const uint8_t px[4] = { r, g, b, a };
			f.write(reinterpret_cast<const char *>(px), 4);
		};
		write1x1RgbaDds(dir / L"g4_diff.dds", 40, 80, 200, 255);
		write1x1RgbaDds(dir / L"g4_mask.dds", 255, 255, 255, 255);
		write1x1RgbaDds(dir / L"g4_glow.dds", 0, 0, 0, 0);
		write1x1RgbaDds(dir / L"g4_glow_lit.dds", 50, 10, 0, 128);

		// Create game SRV heap with 8 default 1x1 white SRVs
		D3D12_RESOURCE_DESC td{};
		td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		td.Width = 1; td.Height = 1; td.DepthOrArraySize = 1; td.MipLevels = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
		ComPtr<ID3D12Resource> gameTex;
		GapCheckHr(ctx.wrappedDevice->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&gameTex)), "G4 S8 gameTex");
		D3D12_DESCRIPTOR_HEAP_DESC shDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		ComPtr<ID3D12DescriptorHeap> gameSrvHeap;
		GapCheckHr(ctx.wrappedDevice->CreateDescriptorHeap(&shDesc, IID_PPV_ARGS(&gameSrvHeap)), "G4 S8 gameSrvHeap");
		const UINT srvInc = ctx.wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		for (UINT i = 0; i < 8; ++i) {
			D3D12_CPU_DESCRIPTOR_HANDLE h{ gameSrvHeap->GetCPUDescriptorHandleForHeapStart().ptr + i * srvInc };
			ctx.wrappedDevice->CreateShaderResourceView(gameTex.Get(), nullptr, h);
		}

		const uint64_t psGameHash = DX12ModHashShaderBytecode(psBin.data, psBin.size);
		D3D12_VERTEX_BUFFER_VIEW vbv{ vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(GapPosUvVertex) };
		D3D12_INDEX_BUFFER_VIEW ibv{ ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R32_UINT };
		const uint32_t ibHash = DX12HashIaBufferContentView(
			ibv.BufferLocation, ibv.SizeInBytes, 0, static_cast<UINT>(ibv.Format), 0);
		GapRequire(ibHash != 0, "G4 S8 compute IB hash");

		for (int mode = 0; mode < 2; ++mode) {
			std::ostringstream ini;
			ini << "namespace = TestPB\n"
				<< "[Constants]\nglobal $cnt = 0\nglobal $st = 0\n"
				<< "[ResourceDiff]\nfilename = g4_diff.dds\n"
				<< "[ResourceMask]\nfilename = g4_mask.dds\n"
				<< "[ResourceGlowTex]\nfilename = " << (mode == 1 ? "g4_glow_lit.dds" : "g4_glow.dds") << "\n"
				<< "[ResourceCurDiff]\nalias_scope = draw\n"
				<< "[ResourceRFXGlow]\nbind_flags = render_target\nformat = DXGI_FORMAT_R16G16B16A16_FLOAT\n"
				<< "[CustomShaderCutDepth]\nscope = caller\nps = g4_rfx_cut_ps.hlsl\ndepth_write_mask = all\n"
				<< "blend[0] = disable\nwrite_mask[0] = 0\nwrite_mask[1] = 0\ndrawindexed = $cnt, $st, 0\n"
				<< "[CustomShaderCutColor]\nscope = caller\ndepth_func = equal\ndepth_write_mask = zero\ndrawindexed = $cnt, $st, 0\n"
				<< "[CustomShaderCapGlow]\nscope = caller\nps = g4_rfx_glow_cap_ps.hlsl\ndepth_write_mask = zero\n"
				<< "blend[0] = disable\nwrite_mask[0] = all\no0 = ResourceRFXGlow\no1 = null\n"
				<< "clear = ResourceRFXGlow 0 0 0 0\ndrawindexed = $cnt, $st, 0\no0 = default\no1 = default\n"
				<< "[CustomShaderGlowComp]\nscope = inline\nvs = g4_rfx_comp_vs.hlsl\nps = g4_rfx_glow_comp_ps.hlsl\n"
				<< "blend[0] = add one inv_src_alpha\nalpha[0] = add zero one\nwrite_mask[1] = 0\n"
				<< "depth_enable = false\ndepth_write_mask = zero\ncull = none\ntopology = triangle_list\n"
				<< "root_const[0] = 2.0\nroot_const[1] = 1.0\nps-t0 = ref ResourceRFXGlow\ndraw = 3, 0\n"
				<< "[CommandListOneSubmesh]\n"
				<< "ps-t3 = ref ResourceMask\nrun = CustomShaderCutDepth\n"
				<< "ps-t3 = ref ResourceCurDiff\nrun = CustomShaderCutColor\n"
				<< "if ResourceRFXGlow->width != o0->width || ResourceRFXGlow->height != o0->height\n"
				<< "  ResourceRFXGlow = copy_desc o0\nendif\n"
				<< "if ResourceRFXGlow->width > 0\n"
				<< "  ps-t3 = ref ResourceGlowTex\n  run = CustomShaderCapGlow\n"
				<< "  ps-t3 = ref ResourceCurDiff\n  run = CustomShaderGlowComp\n"
				<< "endif\n"
				<< "[ShaderOverrideArmIb]\nhash = " << HexHash16Gap(psGameHash) << "\nchecktextureoverride = ib\n"
				<< "[TextureOverrideMultiRfx]\nhash = " << HexHash8Gap(ibHash) << "\nhandling = skip\n"
				<< "ps-t3 = ref ResourceDiff\nResourceCurDiff = ref ResourceDiff\n"
				<< "$cnt = 3\n$st = 0\nrun = CommandListOneSubmesh\n"
				<< "$cnt = 3\n$st = 3\nrun = CommandListOneSubmesh\n"
				<< "$cnt = 3\n$st = 6\nrun = CommandListOneSubmesh\n";
			bool hasWarnings = false;
			reloadIni(ini.str(), &hasWarnings);
			GapRequire(!hasWarnings, "G4 S8 INI parsed without warnings");

			for (int frame = 0; frame < 2; ++frame) {
				ctx.Reset();
				ctx.list->ClearRenderTargetView(rtvs[0], black, 0, nullptr);
				ctx.list->ClearRenderTargetView(rtvs[1], black, 0, nullptr);
				ctx.list->ClearDepthStencilView(dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
				ctx.list->OMSetRenderTargets(2, rtvs, FALSE, &dsv0);
				ctx.list->RSSetViewports(1, &vp8);
				ctx.list->RSSetScissorRects(1, &sc8);
				ID3D12DescriptorHeap *heaps[1] = { gameSrvHeap.Get() };
				ctx.list->SetDescriptorHeaps(1, heaps);
				ctx.list->SetGraphicsRootSignature(srvRs.Get());
				ctx.list->SetGraphicsRootDescriptorTable(0, gameSrvHeap->GetGPUDescriptorHandleForHeapStart());
				ctx.list->SetPipelineState(psoRfxGame.Get());
				ctx.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				ctx.list->IASetVertexBuffers(0, 1, &vbv);
				ctx.list->IASetIndexBuffer(&ibv);
				ctx.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
				ctx.SubmitAndWait();
				ctx.DumpDebugMessages();
			}

			const auto px0 = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 1, 4);
			const auto px1 = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			const auto px2 = ReadRgba8Pixel(ctx, rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 6, 4);
			const auto n1 = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 4, 4);
			const auto n2 = ReadRgba8Pixel(ctx, rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 6, 4);
			if (mode == 0) {
				GapRequire(px0[0] == 40 && px0[1] == 80 && px0[2] == 200, "G4 S8 submesh 0 rendered with zero-alpha glow");
				GapRequire(px1[0] == 40 && px1[1] == 80 && px1[2] == 200, "G4 S8 submesh 1 rendered after namespaced o0=default restore");
				GapRequire(px2[0] == 40 && px2[1] == 80 && px2[2] == 200, "G4 S8 submesh 2 rendered after namespaced o0=default restore");
				GapRequire(n1[1] == 255 && n2[1] == 255, "G4 S8 MRT slot 1 restored by namespaced o1=default on submeshes 1 and 2");
			} else {
				GapRequire(px0[0] >= 68 && px0[0] <= 72 && px0[2] >= 98 && px0[2] <= 102, "G4 S8 submesh 0 blended base diffuse + glow");
				GapRequire(px1[0] >= 68 && px1[0] <= 72 && px1[2] >= 98 && px1[2] <= 102, "G4 S8 submesh 1 blended base diffuse + glow");
				GapRequire(px2[0] >= 68 && px2[0] <= 72 && px2[2] >= 98 && px2[2] <= 102, "G4 S8 submesh 2 blended base diffuse + glow");
				GapRequire(n1[1] == 255 && n2[1] == 255, "G4 S8 inline GlowComp write_mask[1]=0 preserved MRT slot 1");
			}
		}

		// Verify namespaced output-restore keywords (o0/oD/so0 = default|caller) are never prefixed by namespace.
		auto checkNamespacedKeyword = [](const wchar_t *k, const wchar_t *v) {
			Bunny::IniEntry e;
			e.key = k;
			e.value = v;
			e.rawLine = std::wstring(k) + L" = " + v;
			e.iniNamespace = L"TestPB";
			e.hasEquals = true;
			Bunny::CommandListAction act;
			return Bunny::MigotoCommandListParser::ParseSectionAction(e, act, L"CommandListTest", nullptr) &&
				act.resource == v;
		};
		GapRequire(checkNamespacedKeyword(L"o0", L"default") &&
			checkNamespacedKeyword(L"o0", L"caller") &&
			checkNamespacedKeyword(L"oD", L"default") &&
			checkNamespacedKeyword(L"oD", L"caller") &&
			checkNamespacedKeyword(L"so0", L"default") &&
			checkNamespacedKeyword(L"so0", L"caller"),
			"G4 S8 namespaced o0/oD/so0 default|caller keywords stay unprefixed");
	}

	reloadIni("[Constants]\n");
	ctx.DumpDebugMessages();
	GapRequire(ctx.debugErrorCount == 0, "G4 zero D3D12 Debug Layer errors across [CustomShader] merge/flags/SO tests");
	std::filesystem::remove_all(dir, ec);
	std::puts("PASS DX12 G4 [CustomShader] explicit *_state_merge, flags, so_stride, and so_rasterized_stream parity");
}

} // namespace

bool RunDx12ParityGapAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device)
{
	if (argc == 2 && std::strcmp(argv[1], "--d3d11on12-interop") == 0) {
		TestG1D3D11On12Interop(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--device-controls-parity") == 0) {
		TestG2DeviceControlsParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--shader-override-rendering-parity") == 0) {
		TestG3ShaderOverrideAndRenderingParity(factory, device);
		return true;
	}
	if (argc == 2 && std::strcmp(argv[1], "--customshader-remaining-parity") == 0) {
		TestG4CustomShaderRemainingParity(factory, device);
		return true;
	}
	return false;
}

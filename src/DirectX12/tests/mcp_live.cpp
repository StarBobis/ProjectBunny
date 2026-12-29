#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace
{
void Require(HRESULT result, const char *operation)
{
	if (FAILED(result)) {
		std::fprintf(stderr, "%s: 0x%08lx\n", operation, static_cast<unsigned long>(result));
		ExitProcess(1);
	}
}

bool IsProxyObject(IUnknown *object, HMODULE proxy)
{
	const void *release = (*reinterpret_cast<void ***>(object))[2];
	HMODULE owner = nullptr;
	return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(release), &owner) && owner == proxy;
}

bool Requested(const wchar_t *name)
{
	return GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES;
}

void WakeTraceWaiter(std::stop_token stop, HANDLE handle, const wchar_t *name)
{
	Require(SetThreadDescription(GetCurrentThread(), name), "name the wait probe thread");
	while (!stop.stop_requested()) {
		const DWORD result = WaitForSingleObjectEx(handle, 500, FALSE);
		if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT)
			ExitProcess(3);
	}
}

ComPtr<ID3DBlob> Compile(const char *source, const char *profile)
{
	ComPtr<ID3DBlob> code, errors;
	auto hr = D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, "main", profile, 0, 0, &code, &errors);
	if (FAILED(hr) && errors)
		std::fprintf(stderr, "%s\n", static_cast<const char *>(errors->GetBufferPointer()));
	Require(hr, profile);
	return code;
}

ComPtr<ID3D12RootSignature> Root(ID3D12Device *device, const D3D12_ROOT_SIGNATURE_DESC &desc,
	decltype(&D3D12SerializeRootSignature) serialize)
{
	ComPtr<ID3DBlob> data, errors;
	Require(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &data, &errors), "serialize root");
	ComPtr<ID3D12RootSignature> root;
	Require(device->CreateRootSignature(0, data->GetBufferPointer(), data->GetBufferSize(), IID_PPV_ARGS(&root)),
		"create root");
	return root;
}

void WaitForPresent(ID3D12Device *device, ID3D12CommandQueue *queue, HANDLE ready)
{
	// Present adds work after the application's frame fence. Use a separate
	// timeline so recreating the swap chain cannot rewind that frame fence.
	ComPtr<ID3D12Fence> fence;
	Require(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create Present fence");
	Require(queue->Signal(fence.Get(), 1), "signal Present fence");
	Require(fence->SetEventOnCompletion(1, ready), "arm Present fence");
	Require(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0 ? S_OK : E_FAIL, "drain Present");
}

ComPtr<ID3D12Resource> Buffer(ID3D12Device *device, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE, UINT64 width = 48)
{
	D3D12_HEAP_PROPERTIES properties{heap};
	properties.CreationNodeMask = properties.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = width;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = flags;
	ComPtr<ID3D12Resource> resource;
	Require(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(&resource)), "create buffer");
	return resource;
}

ComPtr<ID3D12Resource> CreateEnhancedFrameTarget(ID3D12Device *device, const DXGI_SWAP_CHAIN_DESC1 &swapDesc,
	D3D12_CPU_DESCRIPTOR_HANDLE view, bool depth)
{
	ComPtr<ID3D12Device10> device10;
	D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) ||
		!options.EnhancedBarriersSupported) {
		std::puts("Enhanced barriers unavailable on this WARP device.");
		ExitProcess(77);
	}
	Require(device->QueryInterface(IID_PPV_ARGS(&device10)), "enhanced frame device");
	D3D12_RESOURCE_DESC1 desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = swapDesc.Width;
	desc.Height = swapDesc.Height;
	desc.MipLevels = desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
	desc.Format = depth ? DXGI_FORMAT_D32_FLOAT : swapDesc.Format;
	desc.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_CLEAR_VALUE clear{desc.Format, {0, 1, 1, 1}};
	if (depth)
		clear.DepthStencil = {0.375f, 0};
	ComPtr<ID3D12Resource> target;
	Require(device10->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON,
		&clear, nullptr, 0, nullptr, IID_PPV_ARGS(&target)), "enhanced frame texture");
	target->SetName(depth ? L"EnhancedFrameDepth" : L"EnhancedFrameColor");
	if (depth)
		device->CreateDepthStencilView(target.Get(), nullptr, view);
	else
		device->CreateRenderTargetView(target.Get(), nullptr, view);
	return target;
}

void BeginEnhancedFrameTarget(ID3D12GraphicsCommandList *list, ID3D12Resource *target, bool depth)
{
	ComPtr<ID3D12GraphicsCommandList7> list7;
	Require(list->QueryInterface(IID_PPV_ARGS(&list7)), "enhanced frame command list");
	D3D12_TEXTURE_BARRIER barrier{};
	barrier.SyncBefore = D3D12_BARRIER_SYNC_NONE;
	barrier.SyncAfter = depth ? D3D12_BARRIER_SYNC_DEPTH_STENCIL : D3D12_BARRIER_SYNC_RENDER_TARGET;
	barrier.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
	barrier.AccessAfter = depth ? D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE : D3D12_BARRIER_ACCESS_RENDER_TARGET;
	barrier.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
	barrier.LayoutAfter = depth ? D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE : D3D12_BARRIER_LAYOUT_RENDER_TARGET;
	barrier.pResource = target;
	barrier.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	D3D12_BARRIER_GROUP group{};
	group.Type = D3D12_BARRIER_TYPE_TEXTURE;
	group.NumBarriers = 1;
	group.pTextureBarriers = &barrier;
	list7->Barrier(1, &group);
}

void Transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {resource, subresource, before, after};
	list->ResourceBarrier(1, &barrier);
}
// Real IA and depth attachments for the frame analysis selector regression.
class AnalysisBindings {
public:
	void Initialize(ID3D12Device *device)
	{
		const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
		Require(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&dsvHeap)), "analysis DSV heap");
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = desc.Height = 64;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 2;
		desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_D32_FLOAT;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		D3D12_CLEAR_VALUE clear{};
		clear.Format = desc.Format;
		clear.DepthStencil.Depth = 1.0f;
		D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT};
		properties.CreationNodeMask = properties.VisibleNodeMask = 1;
		Require(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&depth)), "analysis depth");
		depth->SetName(L"Analysis depth target");
		D3D12_DEPTH_STENCIL_VIEW_DESC view{};
		view.Format = desc.Format;
		view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		writable = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		device->CreateDepthStencilView(depth.Get(), &view, writable);
		readOnly.ptr = writable.ptr + device->GetDescriptorHandleIncrementSize(heap.Type);
		view.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
		device->CreateDepthStencilView(depth.Get(), &view, readOnly);

		const UINT16 elements[]{0, 1, 2};
		indices = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
			D3D12_RESOURCE_FLAG_NONE, sizeof(elements));
		const D3D12_RANGE noRead{0, 0};
		void *data = nullptr;
		Require(indices->Map(0, &noRead, &data), "analysis indices");
		std::memcpy(data, elements, sizeof(elements));
		indices->Unmap(0, nullptr);
		ib = {indices->GetGPUVirtualAddress(), sizeof(elements), DXGI_FORMAT_R16_UINT};
	}

	void Draw(ID3D12GraphicsCommandList *list, D3D12_CPU_DESCRIPTOR_HANDLE target, bool useReadOnly, bool mixMips)
	{
		if (mixed)
			Transition(list, depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE, 1);
		if (wasReadOnly)
			Transition(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_READ, D3D12_RESOURCE_STATE_DEPTH_WRITE);
		list->ClearDepthStencilView(writable, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
		if (useReadOnly)
			Transition(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ);
		list->OMSetRenderTargets(1, &target, FALSE, useReadOnly ? &readOnly : &writable);
		if (Requested(L"analysis-nonindexed")) {
			list->IASetIndexBuffer(nullptr);
			list->DrawInstanced(3, 1, 0, 0);
		} else {
			list->IASetIndexBuffer(&ib);
			list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			if (Requested(L"analysis-format-aliases")) {
				list->DrawIndexedInstanced(2, 1, 1, 0, 0);
				list->DrawIndexedInstanced(1, 1, 2, 0, 0);
			}
		}
		if (mixMips)
			Transition(list, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE, 1);
		wasReadOnly = useReadOnly;
		mixed = mixMips;
	}
private:
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	ComPtr<ID3D12Resource> depth, indices;
	D3D12_CPU_DESCRIPTOR_HANDLE writable{}, readOnly{};
	D3D12_INDEX_BUFFER_VIEW ib{};
	bool wasReadOnly = false, mixed = false;
};

}

int main()
{
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
	const bool analysisOptions = Requested(L"analysis-options-bindings");
	const bool nativePassthrough = Requested(L"native-passthrough-test");
	const bool huntingHudOnly = Requested(L"hunting-hud-only-test");
	auto library = LoadLibraryW(L".\\d3d12.dll");
	if (!library)
		return 1;
	auto createDevice = reinterpret_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(library, "D3D12CreateDevice"));
	auto serialize = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
		GetProcAddress(library, "D3D12SerializeRootSignature"));
	auto serializeVersioned = reinterpret_cast<decltype(&D3D12SerializeVersionedRootSignature)>(
		GetProcAddress(library, "D3D12SerializeVersionedRootSignature"));
	if (!createDevice || !serialize || !serializeVersioned)
		return 1;

	const auto getDebug = reinterpret_cast<decltype(&D3D12GetDebugInterface)>(
		GetProcAddress(library, "D3D12GetDebugInterface"));
	ComPtr<ID3D12Debug> debug;
	if (Requested(L"debug-layer")) {
		if (!getDebug || FAILED(getDebug(IID_PPV_ARGS(&debug)))) {
			std::fputs("D3D12 debug layer is unavailable.\n", stderr);
			return 1;
		}
		debug->EnableDebugLayer();
		std::puts("D3D12 debug layer enabled.");
	}
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGIAdapter> adapter;
	ComPtr<ID3D12Device> device;
	// Using a native DXGI factory with a wrapped command queue bypasses the
	// proxy's queue unwrapping. Wait for the real factory hook to be ready.
	const auto deadline = GetTickCount64() + 10000;
	do {
		Require(CreateDXGIFactory1(IID_PPV_ARGS(factory.ReleaseAndGetAddressOf())), "DXGI factory");
		if (IsProxyObject(factory.Get(), library) != nativePassthrough)
			break;
		factory.Reset();
		Sleep(100);
	} while (GetTickCount64() < deadline);
	if (!factory) {
		std::fputs("DXGI factory hook did not become ready.\n", stderr);
		return 1;
	}
	Require(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "WARP adapter");
	Require(createDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "proxy D3D12CreateDevice");
	if (IsProxyObject(device.Get(), library) == nativePassthrough) {
		std::fputs("D3D12 device did not follow the requested forwarding mode.\n", stderr);
		return 1;
	}

	if (Requested(L"exit.dxil")) {
		// Reading b0 triggers DXIL reflection on this thread. Return through
		// normal process teardown with the proxy still loaded.
		ComPtr<ID3DBlob> code;
		Require(D3DReadFileToBlob(L"exit.dxil", &code), "read DXIL");
		D3D12_ROOT_PARAMETER params[2]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[1].Constants.Num32BitValues = 1;
		const auto root = Root(device.Get(), {2, params}, serialize);
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = root.Get();
		desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
		ComPtr<ID3D12PipelineState> pipeline;
		Require(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "DXIL compute PSO");
		if (!GetModuleHandleW(L"dxcompiler.dll"))
			return 1;
		std::puts("DXIL PSO created");
		std::fflush(stdout);
		return 0;
	}

	ComPtr<ID3D12InfoQueue1> messages;
	DWORD cookie = 0;
	if (SUCCEEDED(device.As(&messages)))
		messages->RegisterMessageCallback([](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity,
			D3D12_MESSAGE_ID, LPCSTR text, void *) {
			if (severity <= D3D12_MESSAGE_SEVERITY_WARNING)
				std::fprintf(stderr, "D3D12 %s: %s\n", severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", text);
		}, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
	D3D12_COMMAND_QUEUE_DESC queueDesc{};
	ComPtr<ID3D12CommandQueue> queue;
	Require(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "queue");
	const HWND window = CreateWindowExW(0, L"STATIC", L"ProjectBunny DX12 MCP live audit",
		WS_OVERLAPPEDWINDOW, 0, 0, 128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	if (!window)
		return 1;
	DXGI_SWAP_CHAIN_DESC1 swapDesc{};
	swapDesc.Width = swapDesc.Height = 64;
	swapDesc.Format = huntingHudOnly ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	swapDesc.SampleDesc.Count = 1;
	swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapDesc.BufferCount = 2;
	swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	ComPtr<IDXGISwapChain1> swap1;
	ComPtr<IDXGISwapChain3> swap;
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	const bool testEnhancedFrame = Requested(L"enhanced-frame-rtv");
	heapDesc.NumDescriptors = testEnhancedFrame ? 3 : 2;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	Require(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap)), "RTV heap");
	const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	ComPtr<ID3D12Resource> back[2];
	D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2];
	auto createSwapChain = [&] {
		Require(factory->CreateSwapChainForHwnd(queue.Get(), window, &swapDesc, nullptr, nullptr, &swap1), "swap chain");
		Require(swap1.As(&swap), "swap chain3");
		if (huntingHudOnly) {
			constexpr auto hdr = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			UINT support = 0;
			if (SUCCEEDED(swap->CheckColorSpaceSupport(hdr, &support)) &&
				(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
				Require(swap->SetColorSpace1(hdr), "forward HDR color space");
		}
		for (unsigned i = 0; i < 2; ++i) {
			Require(swap->GetBuffer(i, IID_PPV_ARGS(&back[i])), "back buffer");
			rtvs[i] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
			rtvs[i].ptr += i * stride;
			device->CreateRenderTargetView(back[i].Get(), nullptr, rtvs[i]);
		}
	};
	createSwapChain();
	ComPtr<ID3D12Resource> enhancedTarget;
	D3D12_CPU_DESCRIPTOR_HANDLE enhancedRtv{rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 2 * stride};
	ComPtr<ID3D12DescriptorHeap> enhancedDepthHeap;
	ComPtr<ID3D12Resource> enhancedDepth;
	D3D12_CPU_DESCRIPTOR_HANDLE enhancedDsv{};
	if (testEnhancedFrame) {
		D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
		Require(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&enhancedDepthHeap)), "enhanced DSV heap");
		enhancedDsv = enhancedDepthHeap->GetCPUDescriptorHandleForHeapStart();
		enhancedTarget = CreateEnhancedFrameTarget(device.Get(), swapDesc, enhancedRtv, false);
		enhancedDepth = CreateEnhancedFrameTarget(device.Get(), swapDesc, enhancedDsv, true);
	}
	bool enhancedInitialized = false;
	ComPtr<ID3D12CommandQueue> extraQueue;
	unsigned recreated = 0;

	const auto volatileRange = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
	D3D12_DESCRIPTOR_RANGE1 ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, volatileRange, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 2, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC, 2},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 3, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC, 3},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5, 0, volatileRange, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, volatileRange, 6},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 2, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 7},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 9}};
	D3D12_DESCRIPTOR_RANGE1 samplerRanges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 2},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 5, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
	D3D12_ROOT_PARAMETER1 parameters[10]{};
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[2].DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[4].Constants = {3, 0, 12};
	parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[5].Constants = {4, 0, 4};
	parameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[6].Descriptor.ShaderRegister = 6;
	parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	parameters[7].Descriptor.ShaderRegister = 6;
	parameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	parameters[8].Descriptor.ShaderRegister = 4;
	parameters[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[9].DescriptorTable = {static_cast<UINT>(std::size(samplerRanges)), samplerRanges};
	D3D12_STATIC_SAMPLER_DESC staticSamplers[2]{};
	auto &wrap = staticSamplers[0];
	wrap.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	wrap.AddressU = wrap.AddressV = wrap.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	wrap.MaxAnisotropy = 1;
	wrap.MaxLOD = FLT_MAX;
	wrap.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	staticSamplers[1] = wrap;
	staticSamplers[1].ShaderRegister = 2;
	staticSamplers[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
	staticSamplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC computeRootDesc{};
	computeRootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	computeRootDesc.Desc_1_1 = {static_cast<UINT>(std::size(parameters)), parameters,
		static_cast<UINT>(std::size(staticSamplers)), staticSamplers};
	ComPtr<ID3DBlob> computeSignature;
	Require(serializeVersioned(&computeRootDesc, &computeSignature, nullptr), "serialize compute root");
	ComPtr<ID3D12RootSignature> computeRoot;
	Require(device->CreateRootSignature(0, computeSignature->GetBufferPointer(), computeSignature->GetBufferSize(),
		IID_PPV_ARGS(&computeRoot)), "create compute root");
	D3D12_DESCRIPTOR_RANGE pixelRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3};
	const D3D12_DESCRIPTOR_RANGE pixelCb{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 11};
	D3D12_ROOT_PARAMETER pixelBindings[4]{};
	auto &pixelTable = pixelBindings[0];
	pixelTable.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	pixelTable.DescriptorTable = {1, &pixelRange};
	pixelTable.ShaderVisibility = analysisOptions ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_PIXEL;
	pixelBindings[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	pixelBindings[1].Descriptor.ShaderRegister = 4;
	pixelBindings[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	pixelBindings[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	pixelBindings[2].DescriptorTable = {1, &pixelCb};
	pixelBindings[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	pixelBindings[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	pixelBindings[3].Descriptor.ShaderRegister = 12;
	pixelBindings[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	D3D12_ROOT_SIGNATURE_DESC renderRootDesc{analysisOptions ? 4u : 1u, pixelBindings};
	renderRootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	auto renderRoot = Root(device.Get(), renderRootDesc, serialize);

	auto cs = Compile("ByteAddressBuffer src:register(t0); Texture2D<float4> tex:register(t1); SamplerState gameSampler:register(s5);"
		"RWByteAddressBuffer dst:register(u0);"
		"cbuffer Root:register(b0){uint4 rootMask:packoffset(c0);uint4 rootTail:packoffset(c15);};"
		"cbuffer Table:register(b1){uint4 tableMask:packoffset(c0);uint4 tableTail:packoffset(c15);};"
		"cbuffer Static:register(b2){uint4 staticHead:packoffset(c0);uint4 staticTail:packoffset(c32);};"
		"cbuffer Inline:register(b3){uint4 inlineHead:packoffset(c0);uint4 inlineTail:packoffset(c2);};"
		"cbuffer Secondary:register(b4){uint4 secondMask;};"
		"[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID) {"
		" if(id.y) return; uint4 value=src.Load4(id.x*16)^rootMask^tableMask^rootTail^tableTail^staticHead^staticTail;"
		" value ^= inlineHead ^ inlineTail ^ secondMask ^ uint4(2,4,8,16);"
		" if(tex.SampleLevel(gameSampler,float2(0.03125,0.0625),0).x<0.5) value=0;"
		" dst.Store4(id.x*16,value); }", "cs_5_0");
	D3D12_INDIRECT_ARGUMENT_DESC indirectArgs[2]{};
	indirectArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
	indirectArgs[0].Constant = {4, 0, 1};
	indirectArgs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	const D3D12_COMMAND_SIGNATURE_DESC indirectDesc{16, 2, indirectArgs};
	ComPtr<ID3D12CommandSignature> indirect;
	Require(device->CreateCommandSignature(&indirectDesc, computeRoot.Get(), IID_PPV_ARGS(&indirect)), "inline indirect signature");
	auto indirectBuffer = Buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
		D3D12_RESOURCE_FLAG_NONE, indirectDesc.ByteStride);
	const UINT noGroups[]{17, 0, 1, 1};
	const D3D12_RANGE noRead{0, 0};
	void *indirectData = nullptr;
	Require(indirectBuffer->Map(0, &noRead, &indirectData), "map indirect arguments");
	std::memcpy(indirectData, noGroups, sizeof(noGroups));
	indirectBuffer->Unmap(0, nullptr);
	auto vs = Compile("float4 main(float4 p:POSITION):SV_Position { return p; }", "vs_5_0");
	auto ps = Compile("float4 main():SV_Target { return float4(1,0,0,1); }", "ps_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc{};
	computeDesc.pRootSignature = computeRoot.Get();
	computeDesc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> compute, render, renderReadOnly;
	AnalysisBindings analysisBindings;
	Require(device->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&compute)), "compute PSO");
	const D3D12_INPUT_ELEMENT_DESC input{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT,
		0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC renderDesc{};
	renderDesc.pRootSignature = renderRoot.Get();
	renderDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	renderDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	auto &blend = renderDesc.BlendState.RenderTarget[0];
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	renderDesc.SampleMask = UINT_MAX;
	renderDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	renderDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	renderDesc.RasterizerState.DepthClipEnable = TRUE;
	renderDesc.InputLayout = {&input, 1};
	renderDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	renderDesc.NumRenderTargets = 1;
	renderDesc.RTVFormats[0] = swapDesc.Format;
	renderDesc.SampleDesc.Count = 1;
	if (analysisOptions || testEnhancedFrame) {
		renderDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		renderDesc.DepthStencilState.DepthEnable = TRUE;
		renderDesc.DepthStencilState.DepthWriteMask = testEnhancedFrame ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
		renderDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	}
	Require(device->CreateGraphicsPipelineState(&renderDesc, IID_PPV_ARGS(&render)), "graphics PSO");
	if (analysisOptions) {
		renderDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		Require(device->CreateGraphicsPipelineState(&renderDesc, IID_PPV_ARGS(&renderReadOnly)), "analysis read-only PSO");
		analysisBindings.Initialize(device.Get());
	}
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	ComPtr<ID3D12Fence> fence;
	Require(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
	Require(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "list");
	Require(list->Close(), "initial close");
	Require(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
	const auto ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);

	D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
	srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srvDesc.NumDescriptors = 11;
	srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	Require(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap)), "SRV heap");
	constexpr auto samplerType = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
	D3D12_DESCRIPTOR_HEAP_DESC samplerHeapDesc{samplerType, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> samplerHeap, samplerStaging;
	Require(device->CreateDescriptorHeap(&samplerHeapDesc, IID_PPV_ARGS(&samplerHeap)), "sampler heap");
	samplerHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	Require(device->CreateDescriptorHeap(&samplerHeapDesc, IID_PPV_ARGS(&samplerStaging)), "sampler staging");
	const UINT samplerStride = device->GetDescriptorHandleIncrementSize(samplerType);
	const auto heapCpu = samplerHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE liveSampler{heapCpu.ptr + 3 * samplerStride};
	const auto pointSampler = samplerStaging->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE borderSampler{pointSampler.ptr + samplerStride}, compareSampler{borderSampler.ptr + samplerStride};
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = FLT_MAX;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	device->CreateSampler(&sampler, pointSampler);
	device->CopyDescriptorsSimple(1, {heapCpu.ptr + samplerStride}, pointSampler, samplerType);
	device->CopyDescriptorsSimple(1, liveSampler, pointSampler, samplerType);
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
	sampler.BorderColor[0] = 0.25f;
	device->CreateSampler(&sampler, borderSampler);
	sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
	device->CreateSampler(&sampler, compareSampler);

	auto vertices = Buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	D3D12_HEAP_PROPERTIES textureHeap{D3D12_HEAP_TYPE_DEFAULT};
	textureHeap.CreationNodeMask = textureHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC textureDesc{};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = 16;
	textureDesc.Height = 8;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = analysisOptions ? 3 : 1;
	textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	textureDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> texture;
	Require(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)), "texture");
	device->CreateShaderResourceView(texture.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());
	auto depthDesc = textureDesc;
	depthDesc.Width = depthDesc.Height = depthDesc.MipLevels = 1;
	depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	ComPtr<ID3D12Resource> depth;
	Require(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&depth)), "comparison texture");
	device->CreateShaderResourceView(depth.Get(), nullptr, {srvHeap->GetCPUDescriptorHandleForHeapStart().ptr +
		9 * device->GetDescriptorHandleIncrementSize(srvDesc.Type)});
	auto constants = Buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
		D3D12_RESOURCE_FLAG_NONE, 2560);
	UINT *words = nullptr;
	const D3D12_RANGE noConstantRead{0, 0};
	Require(constants->Map(0, &noConstantRead, reinterpret_cast<void **>(&words)), "map game constants");
	std::fill_n(words, 640, 0u);
	for (UINT offset : {64u, 128u})
		std::fill_n(words + offset, 4, 1u);
	for (UINT i = 0; i < 4; ++i) {
		words[256 + 60 + i] = 10 + i; // c15 in the static b2 view
		words[512 + i] = 20 + i;      // alternative b1 starts at byte 2048
		words[512 + 60 + i] = 30 + i;
		words[512 + 64 + i] = 40 + i; // outside a 256-byte view
	}
	constants->Unmap(0, nullptr);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC tableCb{constants->GetGPUVirtualAddress() + 512, 256};
	auto tableCpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
	tableCpu.ptr += device->GetDescriptorHandleIncrementSize(srvDesc.Type);
	const auto volatileCpu = tableCpu;
	device->CreateConstantBufferView(&tableCb, volatileCpu);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC staticCb{constants->GetGPUVirtualAddress() + 1024, 768};
	tableCpu.ptr += device->GetDescriptorHandleIncrementSize(srvDesc.Type);
	device->CreateConstantBufferView(&staticCb, tableCpu);

	const UINT srvStride = device->GetDescriptorHandleIncrementSize(srvDesc.Type);
	ComPtr<ID3D12Resource> captureBuffer;
	if (analysisOptions)
		captureBuffer = Buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE, 256);
	const D3D12_DESCRIPTOR_HEAP_DESC captureStagingDesc{srvDesc.Type, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	ComPtr<ID3D12DescriptorHeap> captureStaging;
	Require(device->CreateDescriptorHeap(&captureStagingDesc, IID_PPV_ARGS(&captureStaging)), "capture SRV copy source");
	D3D12_CPU_DESCRIPTOR_HANDLE typedCpu{tableCpu.ptr + srvStride}, structCpu{typedCpu.ptr + srvStride}, rawCpu{structCpu.ptr + srvStride};
	D3D12_SHADER_RESOURCE_VIEW_DESC typed{};
	typed.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	typed.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	typed.Format = DXGI_FORMAT_R32_UINT;
	typed.Buffer = {512, 4};
	auto structured = typed;
	structured.Format = DXGI_FORMAT_UNKNOWN;
	structured.Buffer = {128, 1, 16};
	auto raw = typed;
	raw.Format = DXGI_FORMAT_R32_TYPELESS;
	raw.Buffer = {576, 4, 0, D3D12_BUFFER_SRV_FLAG_RAW};
	const D3D12_CPU_DESCRIPTOR_HANDLE volatileOutput{rawCpu.ptr + srvStride}, staticOutput{volatileOutput.ptr + srvStride};
	const D3D12_CPU_DESCRIPTOR_HANDLE captureUavCpu{captureStaging->GetCPUDescriptorHandleForHeapStart().ptr + 2 * srvStride};
	ComPtr<ID3D12Resource> analysisUav;
	D3D12_UNORDERED_ACCESS_VIEW_DESC typedOutput{};
	typedOutput.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	typedOutput.Format = DXGI_FORMAT_R32_UINT;
	typedOutput.Buffer = {1, 3};
	auto rawOutput = typedOutput;
	rawOutput.Format = DXGI_FORMAT_R32_TYPELESS;
	rawOutput.Buffer = {4, 4, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
	device->CreateUnorderedAccessView(vertices.Get(), nullptr, &typedOutput, volatileOutput);
	device->CreateUnorderedAccessView(vertices.Get(), nullptr, &rawOutput, staticOutput);
	auto counter = Buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT + 4);
	auto structuredOutput = typedOutput;
	structuredOutput.Format = DXGI_FORMAT_UNKNOWN;
	structuredOutput.Buffer = {2, 2, 8, D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT};
	device->CreateUnorderedAccessView(vertices.Get(), counter.Get(), &structuredOutput, {staticOutput.ptr + srvStride});
	bool resetOutput = false;
	bool resetSampler = false;
	device->CreateShaderResourceView(constants.Get(), &typed, typedCpu);
	device->CreateShaderResourceView(constants.Get(), &structured, structCpu);
	device->CreateShaderResourceView(constants.Get(), &raw, rawCpu);

	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
	ComPtr<ID3D12DescriptorHeap> cbStaging;
	Require(device->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&cbStaging)), "inherited CBV copy source");
	const D3D12_CONSTANT_BUFFER_VIEW_DESC alternateCb{constants->GetGPUVirtualAddress() + 2048, 256};
	device->CreateConstantBufferView(&alternateCb, cbStaging->GetCPUDescriptorHandleForHeapStart());
	const D3D12_CPU_DESCRIPTOR_HANDLE alternateSrvCpu{cbStaging->GetCPUDescriptorHandleForHeapStart().ptr + srvStride};
	auto alternateRaw = raw;
	alternateRaw.Buffer.FirstElement = 572;
	device->CreateShaderResourceView(constants.Get(), &alternateRaw, alternateSrvCpu);

	auto shortRoot = Buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, 262);
	auto shortDefault = Buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, 262);
	const auto setShort = [&](unsigned char first, unsigned char second) {
		void *mapped = nullptr;
		Require(shortRoot->Map(0, &noRead, &mapped), "map short root CBV");
		const unsigned char data[]{first, 0, 0, 0, second, 0};
		std::memcpy(static_cast<unsigned char *>(mapped) + 256, data, sizeof(data));
		const D3D12_RANGE written{256, 262};
		shortRoot->Unmap(0, &written);
	};
	indirectArgs[0] = {};
	indirectArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
	indirectArgs[0].ConstantBufferView.RootParameterIndex = 6;
	const D3D12_COMMAND_SIGNATURE_DESC rootIndirectDesc{20, 2, indirectArgs};
	ComPtr<ID3D12CommandSignature> rootIndirect;
	Require(device->CreateCommandSignature(&rootIndirectDesc, computeRoot.Get(), IID_PPV_ARGS(&rootIndirect)), "root CBV indirect signature");
	auto rootArguments = Buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, 20);
	const UINT64 address = constants->GetGPUVirtualAddress();
	const UINT arguments[]{static_cast<UINT>(address), static_cast<UINT>(address >> 32), 0, 1, 1};
	Require(rootArguments->Map(0, &noRead, &indirectData), "map indirect CBV arguments");
	std::memcpy(indirectData, arguments, sizeof(arguments));
	rootArguments->Unmap(0, nullptr);
	bool refreshGameTexture = false;
	bool restoreVolatileCb = false, staticCbNull = false, restoreRawSrv = false, staticSrvNull = false;
	const bool wakeTraceTest = Requested(L"submit-wake-test");
	const bool stageGatesTest = Requested(L"stage-gates-test");
	std::jthread longWaiter;
	HANDLE wakeEvent = nullptr;
	HANDLE wakeSemaphore = nullptr;
	std::jthread eventWaiter;
	std::jthread semaphoreWaiter;
	ComPtr<ID3D12DescriptorHeap> wakeDescriptors;
	ComPtr<ID3D12DescriptorHeap> wakeVisibleDescriptors;
	ComPtr<ID3D12Fence> wakeLateFence;
	if (wakeTraceTest) {
		wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		wakeSemaphore = CreateSemaphoreW(nullptr, 0, 1, nullptr);
		if (!wakeEvent || !wakeSemaphore)
			return 3;
		Require(SetThreadDescription(GetCurrentThread(), L"WakeProbeProducer"), "name the signal probe thread");
		eventWaiter = std::jthread(WakeTraceWaiter, wakeEvent, L"WakeProbeEvent");
		semaphoreWaiter = std::jthread(WakeTraceWaiter, wakeSemaphore, L"WakeProbeSemaphore");
		const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
		Require(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&wakeDescriptors)), "CPU sampling descriptors");
		if (stageGatesTest) {
			const D3D12_DESCRIPTOR_HEAP_DESC visible{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
				D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
			Require(device->CreateDescriptorHeap(&visible, IID_PPV_ARGS(&wakeVisibleDescriptors)), "mirror test descriptors");
		}
		Require(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&wakeLateFence)), "delayed wait fence");
	}

	for (UINT64 frame = 1; !Requested(L"stop"); ++frame) {
		if (stageGatesTest && !longWaiter.joinable() && Requested(L"long-wait-test")) {
			longWaiter = std::jthread([] {
				HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				Require(event ? S_OK : E_FAIL, "create long-wait test event");
				const DWORD result = WaitForSingleObject(event, 2345);
				CloseHandle(event);
				Require(result == WAIT_TIMEOUT ? S_OK : E_FAIL, "time out in the long-wait witness probe");
			});
		}
		while (Requested(L"stall") && !Requested(L"crash") && !Requested(L"stop"))
			Sleep(10);
		if (Requested(L"crash"))
			RaiseException(0xe0421234, EXCEPTION_NONCONTINUABLE, 0, nullptr);
		while (analysisOptions && Requested(L"present-only") && !Requested(L"stop")) {
			const bool sample = Requested(L"present-only.sample");
			if (!sample && Requested(L"present-only-step")) {
				Sleep(5);
				continue;
			}
			if (Requested(L"present-only-test")) {
				Require(swap->Present(0, DXGI_PRESENT_TEST), "test present without recording");
			} else if (Requested(L"present-only-step")) {
				DXGI_PRESENT_PARAMETERS params{};
				Require(swap->Present1(0, 0, &params), "present1 without recording a game draw");
			} else {
				Require(swap->Present(0, 0), "present without recording a game draw");
			}
			if (sample)
				Require(MoveFileW(L"present-only.sample", L"present-only.done") ? S_OK : E_FAIL, "acknowledge Present");
			Sleep(30);
		}
		const auto index = swap->GetCurrentBackBufferIndex();
		if (wakeTraceTest) {
			Require(queue->Wait(fence.Get(), frame - 1), "wait for already completed test frame");
			Require(queue->Wait(wakeLateFence.Get(), frame), "enqueue pending test wait");
			Sleep(2);
			Require(wakeLateFence->Signal(frame), "release pending test wait");
		}
		const bool readDispatchPair = Requested(L"dispatch-cbv-restore") && DeleteFileW(L"dispatch-cbv-restore");
		const UINT uploadBytes = analysisOptions ? 4096 : 2560;
		auto upload = Buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
			D3D12_RESOURCE_FLAG_NONE, uploadBytes);
		if (wakeDescriptors) {
			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			const auto src = wakeDescriptors->GetCPUDescriptorHandleForHeapStart();
			const D3D12_CPU_DESCRIPTOR_HANDLE dst = wakeVisibleDescriptors ?
				wakeVisibleDescriptors->GetCPUDescriptorHandleForHeapStart() :
				D3D12_CPU_DESCRIPTOR_HANDLE{src.ptr + device->GetDescriptorHandleIncrementSize(type)};
			const D3D12_CONSTANT_BUFFER_VIEW_DESC view{upload->GetGPUVirtualAddress(), 256};
			// The stage-gate probe interleaves CPU CBV, range copy and visible CBV
			// samples. SelectDescriptorSample can miss a lane for 280 iterations.
			const unsigned iterations = stageGatesTest ? 288 : 192;
			for (unsigned i = 0; i < iterations; ++i) {
				device->CreateConstantBufferView(&view, src);
				device->CopyDescriptors(1, &dst, nullptr, 1, &src, nullptr, type);
				if (stageGatesTest) {
					device->CreateConstantBufferView(&view, dst);
					device->CopyDescriptorsSimple(1, dst, src, type);
				}
			}
		}
		auto source = Buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
		const float triangle[]{-0.6f, -0.6f, 0, 1, 0, 0.6f, 0, 1, 0.6f, -0.6f, 0, 1};
		const D3D12_RANGE noRead{0, 0}, written{0, uploadBytes};
		void *mapped = nullptr;
		Require(upload->Map(0, &noRead, &mapped), "map upload");
		memcpy(mapped, triangle, sizeof(triangle));
		memset(static_cast<char *>(mapped) + 48, 0, 48);
		const UINT counterSeed = 1;
		memcpy(static_cast<char *>(mapped) + 96, &counterSeed, sizeof(counterSeed));
		for (unsigned y = 0; y < 8; ++y)
			for (unsigned x = 0; x < 16; ++x) {
				auto *pixel = static_cast<unsigned char *>(mapped) + 512 + y * 256 + x * 4;
				pixel[0] = pixel[1] = pixel[2] = static_cast<unsigned char>(255 - x * 16);
				pixel[3] = 255;
			}
		if (analysisOptions) {
			memset(static_cast<char *>(mapped) + 2560, 0x51, 1024);
			memset(static_cast<char *>(mapped) + 3584, 0xa7, 512);
		}
		if (readDispatchPair && Requested(L"write-after-texture-copy"))
			static_cast<unsigned char *>(mapped)[512 + 3 * 4] = 239;
		upload->Unmap(0, &written);
		const bool lateOutput = Requested(L"late-game-uav"), nullOutput = Requested(L"null-game-uav");
		const bool lateSampler = Requested(L"late-game-sampler"), wrongSampler = Requested(L"wrong-game-sampler");
		if (resetSampler)
			device->CopyDescriptorsSimple(1, liveSampler, pointSampler, samplerType);
		resetSampler = lateSampler || wrongSampler;
		const bool counterMode = Requested(L"counter-game-uav");
		const bool textureOutput = analysisOptions && Requested(L"analysis-texture-uav");
		if (textureOutput) {
			if (!analysisUav) {
				auto desc = textureDesc;
				desc.Width = 5;
				desc.Height = 3;
				desc.Format = DXGI_FORMAT_R32_UINT;
				desc.MipLevels = 1;
				desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				Require(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&analysisUav)), "create frame analysis texture UAV");
				device->CreateUnorderedAccessView(analysisUav.Get(), nullptr, nullptr, captureUavCpu);
			}
			device->CopyDescriptorsSimple(1, volatileOutput, captureUavCpu, srvDesc.Type);
		} else if (counterMode)
			device->CreateUnorderedAccessView(vertices.Get(), counter.Get(), &structuredOutput, volatileOutput);
		else if (resetOutput)
			device->CreateUnorderedAccessView(vertices.Get(), nullptr, &typedOutput, volatileOutput);
		resetOutput = lateOutput || nullOutput || counterMode || textureOutput;
		const bool lateSrv = Requested(L"late-game-srv"), wrongSrv = Requested(L"wrong-game-srv");
		const bool rewrite = Requested(L"rewrite-game-texture");
		if (rewrite || refreshGameTexture)
			device->CreateShaderResourceView(texture.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());
		refreshGameTexture = rewrite;
		const bool nullSrv = Requested(L"null-static-srv");
		if (staticSrvNull != nullSrv)
			device->CreateShaderResourceView(nullSrv ? nullptr : constants.Get(), &typed, typedCpu);
		staticSrvNull = nullSrv;
		if (restoreRawSrv)
			device->CreateShaderResourceView(constants.Get(), &raw, rawCpu);
		restoreRawSrv = lateSrv || wrongSrv;
		const bool lateConstant = Requested(L"late-game-cbv"), nullConstant = Requested(L"null-game-cbv");
		if (restoreVolatileCb)
			device->CreateConstantBufferView(&tableCb, volatileCpu);
		restoreVolatileCb = lateConstant || nullConstant;
		const bool nullStatic = Requested(L"null-static-cbv");
		if (staticCbNull != nullStatic) {
			device->CreateConstantBufferView(nullStatic ? nullptr : &staticCb, tableCpu);
			staticCbNull = nullStatic;
		}
		Require(allocator->Reset(), "reset allocator");
		Require(list->Reset(allocator.Get(), compute.Get()), "reset command list");
		list->CopyBufferRegion(source.Get(), 0, upload.Get(), 0, sizeof(triangle));
		Transition(list.Get(), source.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		list->CopyBufferRegion(vertices.Get(), 0, upload.Get(), 48, sizeof(triangle));
		Transition(list.Get(), vertices.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		Transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
		list->CopyBufferRegion(counter.Get(), 0, upload.Get(), 48, 4);
		list->CopyBufferRegion(counter.Get(), D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT, upload.Get(), 96, 4);
		Transition(list.Get(), counter.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		D3D12_TEXTURE_COPY_LOCATION texSrc{}, texDst{};
		texSrc.pResource = upload.Get();
		texSrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		texSrc.PlacedFootprint = {512, {textureDesc.Format, 16, 8, 1, 256}};
		texDst.pResource = texture.Get();
		texDst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		list->CopyTextureRegion(&texDst, 0, 0, 0, &texSrc, nullptr);
		if (analysisOptions) {
			texDst.SubresourceIndex = 1;
			texSrc.PlacedFootprint = {2560, {textureDesc.Format, 8, 4, 1, 256}};
			list->CopyTextureRegion(&texDst, 0, 0, 0, &texSrc, nullptr);
			texDst.SubresourceIndex = 2;
			texSrc.PlacedFootprint = {3584, {textureDesc.Format, 4, 2, 1, 256}};
			list->CopyTextureRegion(&texDst, 0, 0, 0, &texSrc, nullptr);
			texDst.SubresourceIndex = 0;
		}
		Transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		texSrc.PlacedFootprint = {0, {depthDesc.Format, 1, 1, 1, 256}};
		texDst.pResource = depth.Get();
		list->CopyTextureRegion(&texDst, 0, 0, 0, &texSrc, nullptr);
		Transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		ID3D12DescriptorHeap *heaps[]{srvHeap.Get(), samplerHeap.Get()};
		list->SetDescriptorHeaps(2, heaps);
		if (textureOutput) {
			const UINT values[4]{0x12345678};
			const D3D12_GPU_DESCRIPTOR_HANDLE gpu{srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + 6 * srvStride};
			list->ClearUnorderedAccessViewUint(gpu, captureUavCpu, analysisUav.Get(), values, 0, nullptr);
		}
		list->SetComputeRootSignature(computeRoot.Get());
		list->SetComputeRootShaderResourceView(0, source->GetGPUVirtualAddress());
		if (!Requested(L"omit-root-srv"))
			list->SetComputeRootShaderResourceView(7, source->GetGPUVirtualAddress() + 16);
		list->SetComputeRootUnorderedAccessView(1, vertices->GetGPUVirtualAddress());
		if (!Requested(L"omit-root-uav"))
			list->SetComputeRootUnorderedAccessView(8, vertices->GetGPUVirtualAddress() + 16);
		list->SetComputeRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
		list->SetComputeRootDescriptorTable(9, {samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr + samplerStride});
		list->SetComputeRootConstantBufferView(3, constants->GetGPUVirtualAddress() + 256);
		const bool shortUpload = Requested(L"short-upload-root"), gpuRoot = Requested(L"short-default-root");
		const auto rootAddress = constants->GetGPUVirtualAddress() + 2048;
		constexpr auto cbRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		if (shortUpload || gpuRoot)
			setShort(3, 4);
		if (gpuRoot) {
			list->CopyBufferRegion(shortDefault.Get(), 256, shortRoot.Get(), 256, 6);
			Transition(list.Get(), shortDefault.Get(), D3D12_RESOURCE_STATE_COPY_DEST, cbRead);
		}
		if (!Requested(L"omit-root-cbv")) {
			auto *shortBuffer = gpuRoot ? shortDefault.Get() : shortRoot.Get();
			list->SetComputeRootConstantBufferView(6, shortUpload || gpuRoot ? shortBuffer->GetGPUVirtualAddress() + 256 : rootAddress);
		}
		const UINT head[]{3, 6, 12, 24}, tail[]{1, 2, 4, 8};
		const UINT zeroMask[4]{};
		list->SetComputeRoot32BitConstants(5, 4, zeroMask, 0);
		list->SetComputeRoot32BitConstants(4, 4, tail, 8);
		list->SetComputeRoot32BitConstants(4, 3, head, 4);
		list->SetComputeRoot32BitConstants(4, 3, head + 1, 1);
		list->SetComputeRoot32BitConstant(4, head[0], 0);
		if (!Requested(L"partial-inline-constants"))
			list->SetComputeRoot32BitConstant(4, 99, 7);
		if (Requested(L"indirect-inline-constants"))
			list->ExecuteIndirect(indirect.Get(), 1, indirectBuffer.Get(), 0, nullptr, 0);
		if (Requested(L"indirect-root-cbv")) {
			list->ExecuteIndirect(rootIndirect.Get(), 1, rootArguments.Get(), 0, nullptr, 0);
			if (Requested(L"rebind-root-cbv"))
				list->SetComputeRootConstantBufferView(6, rootAddress);
		}
		const bool computeIa = Requested(L"compute-ia-getters");
		if (computeIa) {
			const D3D12_VERTEX_BUFFER_VIEW vertex{upload->GetGPUVirtualAddress() + 16, 32, 8};
			const auto indexFormat = Requested(L"compute-index-r16") ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
			const D3D12_INDEX_BUFFER_VIEW index{upload->GetGPUVirtualAddress() + 4, 8, indexFormat};
			const D3D12_RECT clip{1, 2, 8, 9};
			list->IASetVertexBuffers(31, 1, &vertex);
			list->IASetIndexBuffer(&index);
			list->RSSetScissorRects(1, &clip);
		}
		list->Dispatch(1, 1, 1);
		if (computeIa) {
			list->IASetIndexBuffer(nullptr);
			list->IASetVertexBuffers(31, 1, nullptr);
		}
		if (gpuRoot)
			Transition(list.Get(), shortDefault.Get(), cbRead, D3D12_RESOURCE_STATE_COPY_DEST);
		ComPtr<ID3D12Resource> restored;
		if (readDispatchPair) {
			restored = Buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
				D3D12_RESOURCE_FLAG_NONE, 2 * sizeof(triangle));
			const auto readOutput = [&](UINT64 offset) {
				Transition(list.Get(), vertices.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
				list->CopyBufferRegion(restored.Get(), offset, vertices.Get(), 0, sizeof(triangle));
				Transition(list.Get(), vertices.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			};
			readOutput(0);
			list->Dispatch(1, 2, 1);
			readOutput(sizeof(triangle));
		}
		Transition(list.Get(), vertices.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		Transition(list.Get(), back[index].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
		const bool readOnlyDepth = analysisOptions && Requested(L"analysis-read-only-depth");
		list->SetPipelineState(readOnlyDepth ? renderReadOnly.Get() : render.Get());
		list->SetGraphicsRootSignature(renderRoot.Get());
		if (analysisOptions && Requested(L"graphics-cbv-properties")) {
			const auto heapStart = srvHeap->GetGPUDescriptorHandleForHeapStart();
			list->SetGraphicsRootDescriptorTable(2, {heapStart.ptr + srvStride});
			list->SetGraphicsRootConstantBufferView(3, constants->GetGPUVirtualAddress() + 256);
			list->SetGraphicsRootDescriptorTable(2, {heapStart.ptr + 2 * srvStride});
			list->SetGraphicsRootConstantBufferView(3, constants->GetGPUVirtualAddress() + 2048);
		}
		const bool captureTexture = Requested(L"captured-graphics-texture");
		const auto sampledState = analysisOptions ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		if (analysisOptions && Requested(L"captured-root-buffer"))
			list->SetGraphicsRootShaderResourceView(1, captureBuffer->GetGPUVirtualAddress() + 32);
		if (analysisOptions && Requested(L"captured-graphics-buffer")) {
			auto window = typed;
			window.Buffer = {4, 4};
			const D3D12_CPU_DESCRIPTOR_HANDLE cpu{srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 10 * srvStride};
			const D3D12_GPU_DESCRIPTOR_HANDLE gpu{srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + 10 * srvStride};
			device->CreateShaderResourceView(captureBuffer.Get(), &window, cpu);
			list->SetGraphicsRootDescriptorTable(0, gpu);
		} else if (captureTexture) {
			Transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, sampledState);
			auto graphicsSrv = srvHeap->GetGPUDescriptorHandleForHeapStart();
			if (Requested(L"capture-copied-texture")) {
				auto src = captureStaging->GetCPUDescriptorHandleForHeapStart();
				const D3D12_CPU_DESCRIPTOR_HANDLE copy{src.ptr + srvStride};
				const D3D12_CPU_DESCRIPTOR_HANDLE dst{srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + 10 * srvStride};
				D3D12_SHADER_RESOURCE_VIEW_DESC mipView{};
				mipView.Format = textureDesc.Format;
				mipView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				mipView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				mipView.Texture2D.MostDetailedMip = 1;
				mipView.Texture2D.MipLevels = 1;
				device->CreateShaderResourceView(texture.Get(), analysisOptions && Requested(L"capture-mip-subview") ? &mipView : nullptr, src);
				device->CopyDescriptors(1, &copy, nullptr, 1, &src, nullptr, srvDesc.Type);
				device->CopyDescriptorsSimple(1, dst, copy, srvDesc.Type);
				graphicsSrv.ptr += 10 * srvStride;
			}
			list->SetGraphicsRootDescriptorTable(0, graphicsSrv);
		}
		const D3D12_VIEWPORT viewport{0, 0, 64, 64, 0, 1};
		const D3D12_RECT scissor{0, 0, 64, 64};
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		if (enhancedTarget) {
			if (!enhancedInitialized) {
				BeginEnhancedFrameTarget(list.Get(), enhancedTarget.Get(), false);
				BeginEnhancedFrameTarget(list.Get(), enhancedDepth.Get(), true);
				enhancedInitialized = true;
			}
			const float clear[]{0, 1, 1, 1};
			list->ClearRenderTargetView(enhancedRtv, clear, 0, nullptr);
			list->ClearDepthStencilView(enhancedDsv, D3D12_CLEAR_FLAG_DEPTH, 0.375f, 0, 0, nullptr);
		}
		if (!analysisOptions)
			list->OMSetRenderTargets(1, enhancedTarget ? &enhancedRtv : &rtvs[index], FALSE, enhancedDepth ? &enhancedDsv : nullptr);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VERTEX_BUFFER_VIEW vb{vertices->GetGPUVirtualAddress(), sizeof(triangle), 16};
		list->IASetVertexBuffers(0, 1, &vb);
		if (analysisOptions) {
			analysisBindings.Draw(list.Get(), rtvs[index], readOnlyDepth, !readOnlyDepth && Requested(L"analysis-mixed-depth"));
		} else {
			list->DrawInstanced(3, 1, 0, 0);
		}
		Transition(list.Get(), vertices.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
		Transition(list.Get(), texture.Get(), captureTexture ? sampledState :
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		Transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		Transition(list.Get(), back[index].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		Require(list->Close(), "close command list");
		if (lateSampler || wrongSampler) {
			const auto src = wrongSampler ? compareSampler : borderSampler;
			device->CopyDescriptors(1, &liveSampler, nullptr, 1, &src, nullptr, samplerType);
		}
		if (counterMode && (lateOutput || nullOutput)) {
			auto view = structuredOutput;
			view.Buffer.CounterOffsetInBytes = 0;
			device->CreateUnorderedAccessView(vertices.Get(), nullOutput ? nullptr : counter.Get(), &view, volatileOutput);
		} else if (lateOutput) {
			auto shifted = typedOutput;
			shifted.Buffer.FirstElement = 7;
			device->CreateUnorderedAccessView(vertices.Get(), nullptr, &shifted, volatileOutput);
		} else if (nullOutput) {
			device->CreateUnorderedAccessView(nullptr, nullptr, &typedOutput, volatileOutput);
		}
		if (lateSrv)
			device->CopyDescriptorsSimple(1, rawCpu, alternateSrvCpu, srvDesc.Type);
		if (wrongSrv)
			device->CreateShaderResourceView(constants.Get(), &typed, rawCpu);
		if (shortUpload || gpuRoot)
			setShort(7, 13);
		if (lateConstant)
			device->CopyDescriptorsSimple(1, volatileCpu, cbStaging->GetCPUDescriptorHandleForHeapStart(), stagingDesc.Type);
		else if (nullConstant)
			device->CreateConstantBufferView(nullptr, volatileCpu);
		ID3D12CommandList *submitted[]{list.Get()};
		queue->ExecuteCommandLists(1, submitted);
		Require(queue->Signal(fence.Get(), frame), "signal");
		Require(fence->SetEventOnCompletion(frame, ready), "fence completion");
		if (WaitForSingleObject(ready, 5000) != WAIT_OBJECT_0)
			return 2;
		if (restored) {
			const D3D12_RANGE range{0, 2 * sizeof(triangle)};
			void *result = nullptr;
			Require(restored->Map(0, &range, &result), "read both dispatches");
			FILE *out = nullptr;
			if (fopen_s(&out, "dispatch-cbv-restore.tmp", "wb") || !out)
				return 3;
			const auto count = fwrite(result, 1, range.End, out);
			fclose(out);
			restored->Unmap(0, &noRead);
			if (count != range.End || !MoveFileExW(L"dispatch-cbv-restore.tmp", L"dispatch-cbv-restore.bin", MOVEFILE_REPLACE_EXISTING))
				return 3;
		}
		if (testEnhancedFrame && !extraQueue && Requested(L"enhanced-frame-second-queue")) {
			D3D12_COMMAND_QUEUE_DESC queueDesc{};
			queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			Require(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&extraQueue)), "second frame queue");
			ComPtr<ID3D12CommandAllocator> extraAllocator;
			ComPtr<ID3D12GraphicsCommandList> extraList;
			Require(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&extraAllocator)), "second allocator");
			Require(device->CreateCommandList(0, queueDesc.Type, extraAllocator.Get(), nullptr,
				IID_PPV_ARGS(&extraList)), "second command list");
			Require(extraList->Close(), "close second command list");
			ID3D12CommandList *lists[]{extraList.Get()};
			extraQueue->ExecuteCommandLists(1, lists);
			WaitForPresent(device.Get(), extraQueue.Get(), ready);
			FILE *done = nullptr;
			Require(fopen_s(&done, "enhanced-second-queue-submitted", "wb") == 0 ? S_OK : E_FAIL, "acknowledge queue");
			fclose(done);
		}
		Require(swap->Present(0, 0), "present");
		if (nativePassthrough && frame == 16) {
			std::puts("PASS native Device, DXGI and 16 Presents through passthrough profile");
			break;
		}
		if (wakeTraceTest) {
			SetEvent(wakeEvent);
			ReleaseSemaphore(wakeSemaphore, 1, nullptr);
		}
		if (Requested(L"recreate") && recreated < 4) {
			WaitForPresent(device.Get(), queue.Get(), ready);
			for (auto &resource : back)
				resource.Reset();
			swap.Reset();
			swap1.Reset();
			createSwapChain();
			if (++recreated == 4) {
				const auto done = CreateFileW(L"recreated", GENERIC_WRITE, FILE_SHARE_READ, nullptr,
					CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (done != INVALID_HANDLE_VALUE)
					CloseHandle(done);
			}
		}
		Sleep(30);
	}
	if (wakeTraceTest) {
		eventWaiter.request_stop();
		semaphoreWaiter.request_stop();
		eventWaiter.join();
		semaphoreWaiter.join();
		CloseHandle(wakeEvent);
		CloseHandle(wakeSemaphore);
	}
	WaitForPresent(device.Get(), queue.Get(), ready);
	if (cookie)
		messages->UnregisterMessageCallback(cookie);
	CloseHandle(ready);
	return 0;
}

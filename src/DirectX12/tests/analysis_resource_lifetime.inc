static void TestBoundBufferDescriptionLifetime(ID3D12Device *wrapped)
{
	D3D12_HEAP_DESC heapDesc{};
	heapDesc.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	heapDesc.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> heap;
	Check(wrapped->CreateHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto placed = [&](UINT64 width) {
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = width;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> result;
		Check(wrapped->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&result)));
		return result;
	};
	auto original = placed(1024);
	D3D12_DESCRIPTOR_HEAP_DESC tableDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
	ComPtr<ID3D12DescriptorHeap> table;
	Check(wrapped->CreateDescriptorHeap(&tableDesc, IID_PPV_ARGS(&table)));
	const auto captureView = [&](ID3D12Resource *buffer) {
		const auto slot = table->GetCPUDescriptorHandleForHeapStart();
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.FirstElement = 16;
		srv.Buffer.NumElements = 4;
		srv.Buffer.StructureByteStride = 16;
		wrapped->CreateShaderResourceView(buffer, &srv, slot);
		DX12DescriptorSummary view;
		Require(DX12FindDescriptorSummaryByCpuHandle(slot.ptr, &view) && view.viewResourceGeneration,
			"capture the native structured SRV and its allocation identity");
		return view;
	};
	const auto oldView = captureView(original.Get());
	auto *first = DX12WrapperRuntimeUtils::UnwrapResource(original.Get());
	const UINT64 address = original->GetGPUVirtualAddress() + 256;
	const auto record = [] {
		BindingEvent event;
		CommandListBindingState state;
		Require(DX12BindingTracker::BuildEvent(&event, "draw", nullptr, state), "record a draw resource generation");
		return event.resourceIdentityLimit;
	};
	const UINT64 recorded = record();
	D3D12_RESOURCE_DESC desc{};
	Require(DX12FrameAnalysis::GetBoundBufferDescription(address, first, 0, recorded, desc) &&
		desc.Width == 1024 && desc.Alignment == original->GetDesc().Alignment, "bound buffer description uses native GetDesc");
	auto alias = placed(512);
	const auto replacementView = captureView(alias.Get());
	auto *second = DX12WrapperRuntimeUtils::UnwrapResource(alias.Get());
	Require(alias->GetGPUVirtualAddress() + 256 == address &&
		!DX12FrameAnalysis::GetBoundBufferDescription(address, second, 0, record(), desc),
		"ambiguous live placed resources have no unique binding description");
	original.Reset();
	Require(!DX12FrameAnalysis::GetBoundBufferDescription(address, oldView.resource, oldView.viewResourceGeneration, recorded, desc) &&
		!DX12FrameAnalysis::GetBoundBufferDescription(address, replacementView.resource, replacementView.viewResourceGeneration, recorded, desc) &&
		DX12FrameAnalysis::GetBoundBufferDescription(address, replacementView.resource, replacementView.viewResourceGeneration, record(), desc) &&
		desc.Width == 512, "a rewritten structured view cannot describe a prior event at the same VA");
	Require(!DX12FrameAnalysis::GetBoundBufferDescription(address, first, 0, recorded, desc) &&
		!DX12FrameAnalysis::GetBoundBufferDescription(address, second, 0, recorded, desc),
		"expired native identity and a replacement allocation cannot describe the earlier draw");
	Require(DX12FrameAnalysis::GetBoundBufferDescription(address, second, 0, record(), desc) && desc.Width == 512,
		"the next draw can describe the surviving allocation");
}

static void TestBoundTextureDescriptionLifetime(ID3D12Device *wrapped)
{
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
	ComPtr<ID3D12DescriptorHeap> views;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views)));
	const auto slot = views->GetCPUDescriptorHandleForHeapStart();
	const auto texture = [&](UINT width) {
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = width;
		desc.Height = 8;
		desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		ComPtr<ID3D12Resource> result;
		Check(wrapped->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
			nullptr, IID_PPV_ARGS(&result)));
		return result;
	};
	const auto bind = [&](ID3D12Resource *resource) {
		wrapped->CreateShaderResourceView(resource, nullptr, slot);
		DX12FrameResourceBinding binding;
		Require(DX12FindDescriptorSummaryByCpuHandle(slot.ptr, &binding.descriptor) && binding.descriptor.viewResourceGeneration,
			"capture the generation of the actual texture SRV");
		binding.resourceIdentityLimit = binding.descriptor.viewResourceGeneration;
		return binding;
	};
	auto oldTexture = texture(16);
	auto oldBinding = bind(oldTexture.Get());
	const auto selection = DX12AnalysisOptions::Snapshot();
	DX12ResourceDumpIndexWriter current(L".", 0, selection);
	{
		DX12ResourceDumpIndexWriter inFlight(L".", 0, selection);
		auto *pinned = inFlight.PinTexture(oldBinding, nullptr);
		Require(pinned && pinned->GetDesc().Width == 16, "the capture owns the original texture");
		auto replacement = texture(32);
		auto newBinding = bind(replacement.Get());
		oldTexture.Reset();
		Require(inFlight.PinTexture(oldBinding, nullptr) == pinned && pinned->GetDesc().Width == 16,
			"rewriting the slot and releasing the game resource preserve the selected texture");
		const UINT64 currentLimit = newBinding.resourceIdentityLimit;
		newBinding.resourceIdentityLimit = oldBinding.resourceIdentityLimit;
		Require(!current.PinTexture(newBinding, nullptr), "the replacement cannot describe an older event");
		newBinding.resourceIdentityLimit = currentLimit;
		auto *next = current.PinTexture(newBinding, nullptr);
		Require(next && next->GetDesc().Width == 32, "a later event acquires the replacement");
	}
	Require(!current.PinTexture(oldBinding, nullptr), "expired texture generation is skipped before any GPU staging");
}

void TestAnalysisResourceLifetime(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *deviceInterface = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &deviceInterface), "wrap the lifetime fixture device");
	wrapped.Attach(static_cast<ID3D12Device *>(deviceInterface));
	TestBoundBufferDescriptionLifetime(wrapped.Get());
	TestBoundTextureDescriptionLifetime(wrapped.Get());
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = 2;
	desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_D32_FLOAT;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	ComPtr<ID3D12Resource> appResource;
	Check(wrapped->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
		nullptr, IID_PPV_ARGS(&appResource)));
	ComPtr<ID3D12Resource> native = DX12WrapperRuntimeUtils::UnwrapResource(appResource.Get());
	auto lookup = DX12AcquireWrapperResourceRecord(native.Get());
	Require(lookup.record && lookup.owner.Get(), "retain a real ResourceWrapper record");

	std::thread releaseApp([resource = std::move(appResource)]() mutable { resource.Reset(); });
	releaseApp.join();
	D3D12_RESOURCE_BARRIER barriers[9]{};
	auto before = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	for (auto &barrier : barriers) {
		const auto after = before == D3D12_RESOURCE_STATE_DEPTH_WRITE ? D3D12_RESOURCE_STATE_DEPTH_READ :
			D3D12_RESOURCE_STATE_DEPTH_WRITE;
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
		before = after;
	}
	DX12RecordResourceBarrier(ARRAYSIZE(barriers), barriers);
	DX12ResourceCollectQueue::DrainForSnapshot("analysis_resource_lifetime");
	D3D12_RESOURCE_STATES state{};
	bool known = false, observed = false;
	Require(DX12GetResourceCurrentState(native.Get(), &state, &known, &observed) && known && observed &&
		state == D3D12_RESOURCE_STATE_DEPTH_READ && lookup.record->currentState == state,
		"read and update a pinned record after the application releases its last wrapper reference");
	lookup = {};
	Require(!DX12AcquireWrapperResourceRecord(native.Get()).record,
		"releasing the final lookup destroys the wrapper while the native resource remains alive");
	Require(DX12GetResourceCurrentState(native.Get(), &state, &known, &observed) && known && observed &&
		state == D3D12_RESOURCE_STATE_DEPTH_READ, "capture retains the last depth state after wrapper destruction");
}

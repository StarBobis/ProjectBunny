void TestAnalysisResourceLifetime(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *deviceInterface = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &deviceInterface), "wrap the lifetime fixture device");
	wrapped.Attach(static_cast<ID3D12Device *>(deviceInterface));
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

void TestInheritedUavArray(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3DBlob *gameShader)
{
	{
		std::ofstream ini(iniPath);
		ini << "[CustomShaderGameOutputs]\ncs=" << shader.filename().string() << "\ndispatch=1,1,1\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load the independent UAV array");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto live = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
	const D3D12_DESCRIPTOR_RANGE1 ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, live, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 2},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0, live, 3},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 5, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 4}};
	D3D12_ROOT_PARAMETER1 table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {ARRAYSIZE(ranges), ranges};
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	rootDesc.Desc_1_1 = {1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeVersionedRootSignature(&rootDesc, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	pso.CS = {gameShader->GetBufferPointer(), gameShader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const UINT stride = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto cpu = [&](UINT offset) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(offset) * stride}; };
	const auto upload = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 16);
	const std::array<UINT, 4> initial{5,0,0,0};
	void *mapped = nullptr;
	Check(upload->Map(0, nullptr, &mapped));
	memcpy(mapped, initial.data(), sizeof(initial));
	upload->Unmap(0, nullptr);
	D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	auto desc = upload->GetDesc();
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	std::array<ComPtr<ID3D12Resource>, 3> buffers;
	for (auto &buffer : buffers)
		Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)));
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = desc.DepthOrArraySize = desc.MipLevels = 2;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Format = DXGI_FORMAT_R32_UINT;
	ComPtr<ID3D12Resource> image;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&image)));
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.Buffer.NumElements = 1;
	wrapped->CreateShaderResourceView(buffers[2].Get(), &srv, cpu(2));
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Format = DXGI_FORMAT_R32_UINT;
	uav.Buffer.NumElements = 2;
	wrapped->CreateUnorderedAccessView(buffers[0].Get(), nullptr, &uav, cpu(3));
	uav.Buffer.FirstElement = 1;
	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{heapDesc.Type, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	ComPtr<ID3D12DescriptorHeap> staging;
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	const auto stage = staging->GetCPUDescriptorHandleForHeapStart();
	const auto writeOutput = [&](ID3D12Resource *resource) {
		wrapped->CreateUnorderedAccessView(resource, nullptr, &uav, stage);
		wrapped->CopyDescriptorsSimple(1, cpu(4), stage, heapDesc.Type);
	};
	D3D12_UNORDERED_ACCESS_VIEW_DESC slice{};
	slice.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
	slice.Format = desc.Format;
	slice.Texture2DArray = {1, 1, 1, 0};
	wrapped->CreateUnorderedAccessView(image.Get(), nullptr, &slice, cpu(5));

	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = recording.list.Get();
	ID3D12DescriptorHeap *heaps[]{heap.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootDescriptorTable(0, {heap->GetGPUDescriptorHandleForHeapStart().ptr + stride});
	const auto transition = [&](ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to, UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, sub, from, to};
		list->ResourceBarrier(1, &barrier);
	};
	for (const auto &buffer : buffers) {
		list->CopyBufferRegion(buffer.Get(), 0, upload.Get(), 0, sizeof(initial));
		transition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	}
	const auto dispatch = [&] {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, list, L"CustomShaderGameOutputs", &result, &pending);
	};
	writeOutput(buffers[0].Get());
	Require(!dispatch(), "reject two inherited outputs writing the same game buffer");
	writeOutput(buffers[2].Get());
	Require(!dispatch(), "reject an inherited UAV aliasing the live input");
	writeOutput(buffers[1].Get());
	Require(dispatch(), "inherit a mixed static/volatile UAV array and a texture subresource");
	list->Dispatch(1, 1, 1);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 1024);
	for (UINT i = 0; i < buffers.size(); ++i) {
		// A buffer promoted from COMMON can use COMMON as the before-state.
		transition(buffers[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), i * 16, buffers[i].Get(), 0, 16);
		transition(buffers[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
	}
	transition(image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE, 3);
	D3D12_TEXTURE_COPY_LOCATION src{image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	src.SubresourceIndex = 3;
	D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	dst.PlacedFootprint = {512, {desc.Format, 1, 1, 1, 256}};
	list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	transition(image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 3);
	Check(list->Close());
	{
		std::ofstream ini(iniPath);
		ini << "[Constants]\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload before submitting the private UAV descriptors");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto replay = [&](UINT second, UINT shared) {
		ID3D12CommandList *batch[]{list};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		const D3D12_RANGE read{0, 516}, noWrite{};
		Check(readback->Map(0, &read, &mapped));
		const auto *words = static_cast<const UINT *>(mapped);
		const bool correct = words[0] == 15 && words[1] == 31 && words[4] == 5 && words[5] == second &&
			words[8] == 5 && words[9] == shared && words[128] == 35;
		readback->Unmap(0, &noWrite);
		Require(correct, "verify array outputs, restored game UAV, untouched neighbors and mip 1 of slice 1");
	};
	replay(25, 0);
	writeOutput(buffers[2].Get());
	replay(0, 0);
	// Change only the input. The same volatile UAV now becomes writable.
	wrapped->CreateShaderResourceView(upload.Get(), &srv, cpu(2));
	replay(0, 25);
	writeOutput(nullptr);
	replay(0, 0);
	writeOutput(buffers[1].Get());
	replay(25, 0);
}

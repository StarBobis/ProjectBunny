void TestInheritedCounters(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3DBlob *gameShader, bool indirect)
{
	{
		std::ofstream ini(iniPath);
		ini << "[ResourceCounterGroups]\ntype=Buffer\nformat=R32_UINT\ndata=010000000100000001000000\n"
			"[CustomShaderCounters]\ncs=" << shader.filename().string()
			<< (indirect ? "\ndispatchindirect=ResourceCounterGroups,0\n" : "\ndispatch=1,1,1\n");
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load independent counter shader");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto live = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
	const D3D12_DESCRIPTOR_RANGE1 ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0, live, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 2}};
	D3D12_ROOT_PARAMETER1 table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {ARRAYSIZE(ranges), ranges};
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1 = {1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeVersionedRootSignature(&desc, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	DX12RootSignatureSummary layout;
	Require(DX12GetRootSignatureSummary(pso.pRootSignature, &layout) && layout.version == 0x11,
		"the registered root signature retains its serialized 1.1 format");
	const auto generation = layout.registrationGeneration;
	DX12RecordRootSignatureImmediate(pso.pRootSignature, 0, blob->GetBufferPointer(), blob->GetBufferSize());
	Require(DX12GetRootSignatureSummary(pso.pRootSignature, &layout) && layout.version == 0x11 &&
		generation && layout.registrationGeneration != generation && layout.registrationGeneration ==
		DX12GetRootSignatureRegistrationGeneration(pso.pRootSignature),
		"registering the same address invalidates its cached generation and preserves the format");
	pso.CS = {gameShader->GetBufferPointer(), gameShader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline)));

	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{heapDesc.Type, 1};
	ComPtr<ID3D12DescriptorHeap> heap, staging;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	const UINT increment = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto setView = [&](UINT slot, ID3D12Resource *data, ID3D12Resource *counter, UINT offset) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
		view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		view.Buffer = {1, 3, sizeof(UINT), offset};
		// The last visible element may contain this view's own counter.
		if (data && data == counter)
			view.Buffer.NumElements = offset / sizeof(UINT);
		const auto cpu = staging->GetCPUDescriptorHandleForHeapStart();
		wrapped->CreateUnorderedAccessView(data, counter, &view, cpu);
		wrapped->CopyDescriptorsSimple(1, {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(slot) * increment}, cpu, heapDesc.Type);
	};
	constexpr UINT spacing = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
	constexpr UINT pattern[]{10, 20, 30, 40, 1, 2};
	const auto upload = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, sizeof(pattern));
	void *mapped = nullptr;
	Check(upload->Map(0, nullptr, &mapped));
	memcpy(mapped, pattern, sizeof(pattern));
	upload->Unmap(0, nullptr);
	const auto buffer = [&](UINT64 width) {
		auto resourceDesc = upload->GetDesc();
		resourceDesc.Width = width;
		resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
		props.CreationNodeMask = props.VisibleNodeMask = 1;
		ComPtr<ID3D12Resource> result;
		Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &resourceDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result)));
		return result;
	};
	const auto appended = buffer(16), consumed = buffer(16), explicitCounter = buffer(spacing + 4), counts = buffer(2 * spacing + 4);
	const auto otherCounts = buffer(spacing + 4);
	setView(0, appended.Get(), counts.Get(), 0);
	setView(1, consumed.Get(), counts.Get(), spacing);
	setView(2, explicitCounter.Get(), explicitCounter.Get(), spacing);
	setView(3, appended.Get(), nullptr, 0);
	setView(4, consumed.Get(), counts.Get(), spacing);
	setView(5, explicitCounter.Get(), explicitCounter.Get(), spacing);
	DescriptorRecord copied;
	Require(DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(heap->GetCPUDescriptorHandleForHeapStart().ptr + increment,
		heapDesc.Type, &copied) && copied.counterResource == DX12WrapperRuntimeUtils::UnwrapResource(counts.Get()) &&
		copied.counterResourceGeneration && copied.counterResourceGeneration == DX12TrackedBufferGeneration(copied.counterResource),
		"a staged descriptor copy preserves the counter allocation generation");
	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = recording.list.Get();
	const auto transition = [&](ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
		list->ResourceBarrier(1, &barrier);
	};
	for (auto *data : {appended.Get(), consumed.Get(), explicitCounter.Get()})
		list->CopyBufferRegion(data, 0, upload.Get(), 0, 16);
	list->CopyBufferRegion(explicitCounter.Get(), spacing, upload.Get(), 16, 4);
	list->CopyBufferRegion(counts.Get(), 0, upload.Get(), 16, 4);
	list->CopyBufferRegion(counts.Get(), spacing, upload.Get(), 20, 4);
	list->CopyBufferRegion(counts.Get(), 2 * spacing, upload.Get(), 16, 4);
	list->CopyBufferRegion(otherCounts.Get(), spacing, upload.Get(), 16, 4);
	for (auto *resource : {appended.Get(), consumed.Get(), explicitCounter.Get(), counts.Get(), otherCounts.Get()})
		transition(resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12DescriptorHeap *heaps[]{heap.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootDescriptorTable(0, {heap->GetGPUDescriptorHandleForHeapStart().ptr + 3 * UINT64(increment)});
	const auto dispatch = [&] {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, list, L"CustomShaderCounters", &result, &pending);
	};
	Require(!dispatch(), "missing static append counter rejects the dispatch");
	list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	setView(1, consumed.Get(), counts.Get(), 0);
	Require(!dispatch(), "different data buffers cannot access the same four counter bytes");
	setView(1, consumed.Get(), nullptr, 0);
	Require(dispatch(), "a volatile counter can first be assigned while recording");
	list->Dispatch(1, 1, 1);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 52);
	for (auto *resource : {appended.Get(), explicitCounter.Get(), counts.Get(), otherCounts.Get()})
		transition(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->CopyBufferRegion(readback.Get(), 0, appended.Get(), 0, 16);
	list->CopyBufferRegion(readback.Get(), 16, explicitCounter.Get(), 0, 16);
	list->CopyBufferRegion(readback.Get(), 32, explicitCounter.Get(), spacing, 4);
	for (UINT i = 0; i < 3; ++i)
		list->CopyBufferRegion(readback.Get(), 36 + 4 * i, counts.Get(), i * spacing, 4);
	list->CopyBufferRegion(readback.Get(), 48, otherCounts.Get(), spacing, 4);
	for (auto *resource : {appended.Get(), explicitCounter.Get(), counts.Get(), otherCounts.Get()})
		transition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
	transition(consumed.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	Check(list->Close());
	{ std::ofstream ini(iniPath); ini << "[Constants]\n"; }
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload with a live counter dispatch");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto replay = [&](UINT value, UINT remaining, UINT alternate, UINT other = 1) {
		ID3D12CommandList *batch[]{list};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		const D3D12_RANGE read{0, 52}, noWrite{};
		Check(readback->Map(0, &read, &mapped));
		const UINT expected[]{10, 20, value ? 100 + value : 777, value ? 777u : 40u,
			10, 20, value ? value : 30, value ? 1u : 0u, value ? 1u : 0u, value ? 3u : 2u, remaining, alternate, other};
		const bool correct = !memcmp(expected, mapped, sizeof(expected));
		readback->Unmap(0, &noWrite);
		Require(correct, "verify Append, Consume, explicit increment/decrement and the restored game's next append");
	};
	replay(0, 2, 1);
	setView(1, consumed.Get(), counts.Get(), spacing);
	replay(30, 1, 1);
	setView(1, consumed.Get(), otherCounts.Get(), spacing);
	replay(20, 2, 1, 0);
	setView(1, consumed.Get(), counts.Get(), 2 * spacing);
	replay(20, 2, 0);
	setView(1, consumed.Get(), counts.Get(), 0);
	replay(0, 2, 1);
	setView(1, nullptr, nullptr, 0);
	replay(0, 2, 1);
	setView(1, consumed.Get(), counts.Get(), spacing);
	replay(30, 1, 1);
}

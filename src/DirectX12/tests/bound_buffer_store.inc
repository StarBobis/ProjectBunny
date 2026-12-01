void TestBoundBufferStore(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	const std::filesystem::path &counter, ID3DBlob *caller)
{
	constexpr char vertexCode[] = "float4 main(uint i:SV_VertexID):SV_Position{return float4(0,i,0,1);}";
	ComPtr<ID3DBlob> vertex;
	Check(D3DCompile(vertexCode, sizeof(vertexCode) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vertex, nullptr));
	const auto writeConfig = [&](bool gpuCounter) {
		std::ofstream config(ini);
		config << "[Constants]\nglobal $r=1\nglobal $t=2\nglobal $groups=0\nglobal $oob=-4\nglobal $probe=29\n";
		for (const auto stage : {std::string("vs"), std::string("cs")}) {
			config << "[CommandList" << stage << "]\n$r=1\n$t=2\n$oob=-4\n"
				"store=$r," << stage << "-cb0,0\nstore=$t," << stage << "-cb1,128.875\n"
				"store=$oob," << stage << "-cb0,256\n$groups=$r+$t\n";
			if (gpuCounter)
				config << "clear=ResourceBoundCount\nrun=CustomShaderCount\n";
		}
		config << "[CommandListProbe]\nstore=$probe,vs-cb0,0\nstore=$probe,vs-cb1,128\n"
			"[ShaderOverrideBoundVs]\nhash=" << std::hex << DX12ModHashShaderBytecode(vertex->GetBufferPointer(), vertex->GetBufferSize()) <<
			"\nrun=CommandListvs\nhandling=skip\n[ShaderOverrideBoundCs]\nhash=" <<
			DX12ModHashShaderBytecode(caller->GetBufferPointer(), caller->GetBufferSize()) << "\nrun=CommandListcs\n";
		if (gpuCounter)
			config << "[ResourceBoundCount]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n"
				"[CustomShaderCount]\ncs=" << counter.filename().string() << "\ncs-u0=ResourceBoundCount\ndispatch=$groups,1,1\n";
	};
	const auto reload = [&] {
		Require(DX12ModRuntimeLoad(ini.c_str()), "load game CBV Store commands");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	writeConfig(true);
	reload();

	D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 1};
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[1].DescriptorTable = {1, &range};
	const D3D12_ROOT_SIGNATURE_DESC layout{2, params};
	ComPtr<ID3DBlob> serialized;
	Check(D3D12SerializeRootSignature(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
	compute.pRootSignature = root.Get();
	compute.CS = {caller->GetBufferPointer(), caller->GetBufferSize()};
	ComPtr<ID3D12PipelineState> cs;
	Check(wrapped->CreateComputePipelineState(&compute, IID_PPV_ARGS(&cs)));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC draw{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &draw);
	draw.pRootSignature = root.Get();
	draw.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
	draw.NumRenderTargets = 0;
	draw.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
	ComPtr<ID3D12PipelineState> vs;
	Check(wrapped->CreateGraphicsPipelineState(&draw, IID_PPV_ARGS(&vs)));

	const auto buffer = [&](float first, float last) {
		auto upload = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 768);
		const D3D12_RANGE noRead{};
		void *data = nullptr;
		Check(upload->Map(0, &noRead, &data));
		auto *values = static_cast<float *>(data);
		values[0] = first;
		values[64] = 17;
		values[128] = last;
		upload->Unmap(0, nullptr);
		return upload;
	};
	const auto a = buffer(5, 4), b = buffer(7, 3);
	const auto gpuOnly = Buffer(wrapped, D3D12_HEAP_TYPE_DEFAULT, 768);
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto heapGpu = heap->GetGPUDescriptorHandleForHeapStart();
	const auto stride = wrapped->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto descriptor = [&](ID3D12Resource *resource, unsigned pair) {
		auto slot = heap->GetCPUDescriptorHandleForHeapStart();
		slot.ptr += (2 * pair + 1) * stride;
		D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
		if (resource)
			cbv = {resource->GetGPUVirtualAddress() + 256, 256};
		wrapped->CreateConstantBufferView(resource ? &cbv : nullptr, slot);
	};
	const auto bind = [&](List &commands, bool graphics, ID3D12Resource *upload, unsigned pair) {
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		commands.list->SetDescriptorHeaps(1, heaps);
		const D3D12_GPU_DESCRIPTOR_HANDLE base{heapGpu.ptr + 2 * pair * stride};
		if (graphics) {
			commands.list->SetGraphicsRootSignature(root.Get());
			commands.list->SetGraphicsRootConstantBufferView(0, upload->GetGPUVirtualAddress() + 256);
			commands.list->SetGraphicsRootDescriptorTable(1, base);
		} else {
			commands.list->SetComputeRootSignature(root.Get());
			commands.list->SetComputeRootConstantBufferView(0, upload->GetGPUVirtualAddress() + 256);
			commands.list->SetComputeRootDescriptorTable(1, base);
		}
	};
	const auto variable = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
	const auto check = [&](List &commands, bool graphics, float r, float t, float oob) {
		if (graphics) {
			commands.list->SetPipelineState(vs.Get());
			commands.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			commands.list->DrawInstanced(3, 1, 0, 0);
		} else {
			commands.list->SetPipelineState(cs.Get());
			commands.list->Dispatch(1, 1, 1);
		}
		if (variable(L"$r") != r || variable(L"$t") != t || variable(L"$oob") != oob || variable(L"$groups") != r + t)
			fprintf(stderr, "Bound CBV Store (%s) root=%g/%g table=%g/%g oob=%g/%g groups=%g\n",
				graphics ? "draw" : "dispatch", variable(L"$r"), r, variable(L"$t"), t, variable(L"$oob"), oob, variable(L"$groups"));
		Require(variable(L"$r") == r && variable(L"$t") == t && variable(L"$oob") == oob && variable(L"$groups") == r + t,
			"the next scalar evaluation sees the current physical float for each bound CBV");
	};
	const auto nativeList = [](List &commands) {
		return static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	};
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto result = Buffer(device, D3D12_HEAP_TYPE_READBACK, 5 * sizeof(UINT));
	const auto capture = [&](List &commands, unsigned index) {
		const auto count = EnsureLoadedResourceForPreSkin(device, L"ResourceBoundCount");
		Require(count && count->uavResource, "the CBV Store triggered its GPU consumer");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {count->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		auto *native = nativeList(commands);
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(result.Get(), index * sizeof(UINT), count->uavResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
	};
	descriptor(a.Get(), 0);
	descriptor(b.Get(), 1);
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	bind(commands, true, a.Get(), 0);
	check(commands, true, 5, 4, 0);
	capture(commands, 0);
	bind(commands, true, b.Get(), 1);
	check(commands, true, 7, 3, 0);
	capture(commands, 1);
	bind(commands, false, a.Get(), 1);
	check(commands, false, 5, 3, 0);
	capture(commands, 2);
	reload();
	check(commands, false, 1, 2, -4);
	capture(commands, 3);
	bind(commands, false, b.Get(), 0);
	check(commands, false, 7, 4, 0);
	capture(commands, 4);
	Check(commands.list->Close());
	commands.Submit(queue.Get());
	Drain(device, queue.Get());
	void *mapped = nullptr;
	const D3D12_RANGE bytes{0, 5 * sizeof(UINT)}, noWrite{};
	Check(result->Map(0, &bytes, &mapped));
	std::array<UINT, 5> actual{};
	std::memcpy(actual.data(), mapped, sizeof(actual));
	result->Unmap(0, &noWrite);
	Require(actual == std::array<UINT, 5>{9, 10, 8, 3, 11}, "real GPU dispatches use current bound floats across draws, dispatches and F10");

	const auto reject = [&](List &list) {
		MigotoCommandVmUtils::SetGlobal(L"$probe", 29);
		DX12ModIaReplacement replacement;
		std::vector<DX12PendingResourceViewRequest> pending;
		RunNamedCommandList(device, nativeList(list), L"CommandListProbe", &replacement, &pending);
		Require(variable(L"$probe") == 29, "closed or expired bindings preserve the destination");
	};
	reject(commands);
	writeConfig(false);
	reload();
	List afterReload(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	afterReload.list->SetGraphicsRootSignature(root.Get());
	check(afterReload, true, 1, 2, -4);
	bind(afterReload, true, b.Get(), 0);
	check(afterReload, true, 7, 4, 0);
	descriptor(b.Get(), 0);
	check(afterReload, true, 7, 3, 0);
	reload();
	check(afterReload, true, 1, 2, -4);
	descriptor(b.Get(), 0);
	bind(afterReload, true, a.Get(), 0);
	check(afterReload, true, 5, 3, 0);
	descriptor(nullptr, 0);
	bind(afterReload, true, gpuOnly.Get(), 0);
	check(afterReload, true, 1, 2, -4);
	bind(afterReload, false, a.Get(), 1);
	check(afterReload, false, 5, 3, 0);
	// Two live placed resources can expose the same VA. Refuse to guess which
	// resource supplied a binding even when the newest alias is CPU-mappable.
	D3D12_HEAP_DESC placement{};
	placement.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	placement.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	placement.Properties.CreationNodeMask = placement.Properties.VisibleNodeMask = 1;
	placement.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> allocation;
	Check(wrapped->CreateHeap(&placement, IID_PPV_ARGS(&allocation)));
	const auto description = a->GetDesc();
	ComPtr<ID3D12Resource> placed, alias;
	for (auto *resource : {placed.GetAddressOf(), alias.GetAddressOf()})
		Check(wrapped->CreatePlacedResource(allocation.Get(), 0, &description, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(resource)));
	Require(placed->GetGPUVirtualAddress() == alias->GetGPUVirtualAddress(), "real placed aliases reuse the bound GPU VA");
	descriptor(placed.Get(), 0);
	bind(afterReload, true, alias.Get(), 0);
	reject(afterReload);
	auto expired = buffer(21, 22);
	descriptor(expired.Get(), 0);
	bind(afterReload, true, expired.Get(), 0);
	expired.Reset();
	const auto replacement = buffer(31, 32);
	reject(afterReload);
	descriptor(replacement.Get(), 0);
	bind(afterReload, true, replacement.Get(), 0);
	check(afterReload, true, 31, 32, 0);
	// Closing a list that referenced the released root CBV would itself be
	// invalid D3D12. Discard this unsubmitted recording after the CPU check.
	afterReload.list.Reset();
	// CreateCommandList1 starts closed. Its first Reset must open a clean
	// recording even if the allocator was just used by another command list.
	ComPtr<ID3D12Device4> device4;
	Check(wrapped->QueryInterface(IID_PPV_ARGS(&device4)));
	ComPtr<ID3D12GraphicsCommandList> fresh;
	Check(device4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&fresh)));
	afterReload.list = fresh;
	const auto *closed = DX12CommandListRuntime::GetStatePtrFast(nativeList(afterReload));
	Require(closed && closed->recordingClosed, "CreateCommandList1 begins closed");
	reject(afterReload);
	Check(afterReload.allocator->Reset());
	Check(afterReload.list->Reset(afterReload.allocator.Get(), nullptr));
	afterReload.list->SetGraphicsRootSignature(root.Get());
	check(afterReload, true, 1, 2, -4);
	bind(afterReload, true, b.Get(), 1);
	check(afterReload, true, 7, 3, 0);
	Check(afterReload.list->Close());
	printf("PASS bound CBV Store GPU counts: %u %u %u %u %u\n", actual[0], actual[1], actual[2], actual[3], actual[4]);
}

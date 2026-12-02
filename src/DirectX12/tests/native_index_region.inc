void TestIndexBufferRegions(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	ID3D12RootSignature *root, ID3D12PipelineState *pipeline)
{
	const auto shader = iniPath.parent_path() / (iniPath.stem().wstring() + L"-index-region.hlsl");
	std::ofstream(shader) << "Buffer<uint> src:register(t0);RWBuffer<uint> dst:register(u0);"
		"[numthreads(1,1,1)]void main(){uint n;src.GetDimensions(n);dst[0]=n;dst[1]=src[0];dst[2]=src[1];dst[3]=src[n-1];}";
	const std::string sections =
		"[ResourceIndexSeed]\ntype=Buffer\nformat=R8_UINT\ndata=R8_UINT 221 222 223\n"
		"[ResourceIndexSlice]\ntype=Buffer\n[ResourceIndexBytes]\ntype=Buffer\nformat=R8_UINT\n"
		"[ResourceIndexLocal]\ntype=Buffer\nformat=R16_UINT\nstride=2\ndata=R16_UINT 0 1 1234 4321 1111 2222 6 7\n"
		"[ResourceIndexAlias]\n[ResourceIndexOut]\ntype=RWBuffer\nformat=R32_UINT\narray=4\n"
		"[CustomShaderIndexSample]\ncs=" + shader.filename().string() +
		"\ncs-t0=ResourceIndexAlias\ncs-u0=ResourceIndexOut\ndispatch=1,1,1\n"
		"[CommandListIndexTyped]\nResourceIndexSlice=copy ResourceIndexSeed->Region(0,3)\n"
		"ResourceIndexSlice=copy IB->Region(4,8)\nResourceIndexAlias=ref ResourceIndexSlice\nrun=CustomShaderIndexSample\n"
		"[CommandListIndexBytes]\nResourceIndexBytes=copy ib->Region(1,5)\n"
		"ResourceIndexBytes=copy ib->Region(64,4)\nResourceIndexBytes=copy ib->Region(4,0)\n"
		"ResourceIndexAlias=ref ResourceIndexBytes\nrun=CustomShaderIndexSample\n"
		"[CommandListIndexLocal]\nib=ResourceIndexLocal\nrun=CommandListIndexTyped\n"
		"[CommandListVertexLocal]\nvb31=ResourceIndexLocal\nResourceIndexBytes=copy ResourceIndexSeed->Region(0,3)\n"
		"ResourceIndexBytes=copy vb31->Region(4,8)\n"
		"ResourceIndexAlias=ref ResourceIndexBytes\nrun=CustomShaderIndexSample\n"
		"[ShaderOverrideIndexRegions]\nhash=01234aacd0190503\nrun=CommandListIndexTyped\nrun=CommandListIndexBytes\n";
	const auto load = [&](const std::string &config) {
		std::ofstream(iniPath) << config;
		Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load index regions");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load(sections);
	const auto upload = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 64);
	std::array<unsigned char, 64> data{};
	for (size_t i = 0; i < data.size(); ++i)
		data[i] = static_cast<unsigned char>(i * 37 + 11);
	void *memory = nullptr;
	const D3D12_RANGE noRead{};
	Check(upload->Map(0, &noRead, &memory));
	memcpy(memory, data.data(), data.size());
	upload->Unmap(0, nullptr);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	const auto desc = upload->GetDesc();
	ComPtr<ID3D12Resource> gpu;
	Check(wrapped->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(&gpu)));
	using Sample = std::array<UINT, 4>;
	const Sample seed{3, 221, 222, 223}, bytes{5, 48, 85, 196};
	const Sample r16{4, 0xc49f, 0x0ee9, 0xa27d}, r32{2, 0x0ee9c49f, 0xa27d5833, 0xa27d5833};
	const std::array expected{seed, r16, bytes, r32, seed, r32, seed, r32, seed, seed, seed, Sample{4, 1234, 4321, 2222}, Sample{8, 210, 4, 8}};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(expected));
	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto setup = [&] {
		recording.list->SetPipelineState(pipeline);
		recording.list->SetComputeRootSignature(root);
	};
	setup();
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	size_t count = 0;
	const auto sample = [&](const wchar_t *name) {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		const bool ran = RunNamedCommandList(device, native, name, &result, &pending);
		if (!ran)
			fwprintf(stderr, L"index region sample %zu failed to run %ls\n", count, name);
		Require(ran, "run index region GPU consumer");
		const auto *out = EnsureLoadedResourceForPreSkin(device, L"ResourceIndexOut");
		Require(out && out->uavResource, "index region shader created its UAV");
		D3D12_RESOURCE_BARRIER b{};
		b.Transition = {out->uavResource, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &b);
		recording.list->CopyBufferRegion(readback.Get(), sizeof(Sample) * count++, out->uavResource, 0, sizeof(Sample));
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		recording.list->ResourceBarrier(1, &b);
	};
	const auto bind = [&](ID3D12Resource *resource, DXGI_FORMAT format) {
		const D3D12_INDEX_BUFFER_VIEW view{resource->GetGPUVirtualAddress() + 16, 8, format};
		recording.list->IASetIndexBuffer(&view);
	};
	constexpr auto typed = L"CommandListIndexTyped";
	sample(typed);
	bind(upload.Get(), DXGI_FORMAT_R16_UINT);
	sample(typed);
	sample(L"CommandListIndexBytes");
	bind(upload.Get(), DXGI_FORMAT_R32_UINT);
	sample(typed);
	recording.list->CopyBufferRegion(gpu.Get(), 0, upload.Get(), 0, data.size());
	bind(gpu.Get(), DXGI_FORMAT_R32_UINT);
	sample(typed);
	constexpr auto indexRead = D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	D3D12_RESOURCE_BARRIER transition{};
	transition.Transition = {gpu.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, indexRead};
	recording.list->ResourceBarrier(1, &transition);
	sample(typed);
	// Re-enabling IA tracking starts a new epoch. The same recording must observe both the view and a transition.
	load("[Constants]\n");
	load(sections);
	setup();
	bind(gpu.Get(), DXGI_FORMAT_R32_UINT);
	sample(typed);
	transition.Transition.StateBefore = indexRead;
	transition.Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER;
	recording.list->ResourceBarrier(1, &transition);
	sample(typed);
	recording.list->IASetIndexBuffer(nullptr);
	sample(typed);
	// Both aliases contain this view. A region can extend outside its eight-byte IA window,
	// so a VA-only cache hit cannot identify which allocation supplies its bounds.
	D3D12_HEAP_DESC placement{};
	placement.SizeInBytes = 2 * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	placement.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	placement.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> allocation;
	Check(wrapped->CreateHeap(&placement, IID_PPV_ARGS(&allocation)));
	const auto placed = [&](UINT64 offset, UINT64 width) {
		auto description = desc;
		description.Width = width;
		ComPtr<ID3D12Resource> buffer;
		Check(wrapped->CreatePlacedResource(allocation.Get(), offset, &description, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&buffer)));
		return buffer;
	};
	constexpr UINT alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	const auto full = placed(0, 2 * alignment);
	const auto front = placed(0, 64);
	const auto back = placed(alignment, 64);
	Require(full->GetGPUVirtualAddress() == front->GetGPUVirtualAddress() &&
		full->GetGPUVirtualAddress() + alignment == back->GetGPUVirtualAddress(), "real placed index aliases overlap");
	bind(full.Get(), DXGI_FORMAT_R32_UINT);
	sample(typed);
	// The start is unique, but the last four bytes lie in a second live allocation.
	const D3D12_INDEX_BUFFER_VIEW crosses{full->GetGPUVirtualAddress() + alignment - 4, 8, DXGI_FORMAT_R32_UINT};
	recording.list->IASetIndexBuffer(&crosses);
	sample(typed);
	sample(L"CommandListIndexLocal");
	sample(L"CommandListVertexLocal");
	Require(count == expected.size(), "all index region samples recorded");
	Check(recording.list->Close());
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());
	std::array<Sample, expected.size()> actual{};
	const D3D12_RANGE range{0, sizeof(actual)}, noWrites{};
	Check(readback->Map(0, &range, &memory));
	memcpy(actual.data(), memory, sizeof(actual));
	readback->Unmap(0, &noWrites);
	for (size_t i = 0; i < expected.size(); ++i) {
		if (actual[i] != expected[i])
			fprintf(stderr, "index region %zu got %08x/%08x/%08x/%08x expected %08x/%08x/%08x/%08x\n", i,
				actual[i][0], actual[i][1], actual[i][2], actual[i][3], expected[i][0], expected[i][1], expected[i][2], expected[i][3]);
		Require(actual[i] == expected[i], "index region preserves the physical bytes and native element format through an alias");
	}
	std::filesystem::remove(shader);
}

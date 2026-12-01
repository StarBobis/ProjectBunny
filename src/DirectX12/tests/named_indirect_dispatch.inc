void TestNamedIndirectDispatch(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	const std::filesystem::path &writer, const std::filesystem::path &counter, ID3DBlob *caller)
{
	{
		std::ofstream config(ini);
		config << "[Constants]\nglobal $offset=4\n"
			"[ResourceGpuArgs]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\n"
			"[ResourceUploadedArgs]\ntype=Buffer\nformat=R32_UINT\ndata=00000000020000000300000001000000\n"
			"[ResourceZeroArgs]\ntype=Buffer\nformat=R32_UINT\ndata=000000000100000001000000\n"
			"[ResourceSaved]\ntype=Buffer\nformat=R32_UINT\n"
			"[ResourceCount]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n[ResourceEmpty]\n"
			"[CustomShaderWriteArgs]\ncs=" << writer.filename().string() <<
			"\ncs-u0=ResourceGpuArgs\ncs-u1=ResourceCount\ndispatch=1,1,1\n";
		const auto addConsumer = [&](const char *name, const char *arguments) {
			config << "[CustomShader" << name << "]\ncs=" << counter.filename().string() <<
				"\ncs-u0=ResourceCount\ndispatchindirect=" << arguments << '\n';
		};
		addConsumer("Gpu", "ResourceAlias, $offset");
		addConsumer("Snapshot", "ResourceSaved,4");
		addConsumer("Upload", "ResourceUploadedArgs, 4");
		addConsumer("Zero", "ResourceZeroArgs, 0");
		addConsumer("Unaligned", "ResourceUploadedArgs, 2");
		addConsumer("Short", "ResourceUploadedArgs, 8");
		addConsumer("Empty", "ResourceEmpty, 0");
		addConsumer("Missing", "ResourceUnknown, 0");
		addConsumer("ClearedGroups", "ResourceClearGroups,0");
		config << "[ResourceClearGroups]\ntype=RWBuffer\nformat=R32G32B32A32_UINT\narray=1\ncompute_scope=recording\nmax_copies_per_frame=1\n"
			"[ResourceClearAlias]\n[CommandListClearGroups]\nResourceClearAlias=ref ResourceClearGroups\nclear=ResourceCount\n"
			"clear=ResourceClearAlias 3 2 1 0\nrun=CustomShaderClearedGroups\n"
			"clear=ResourceClearAlias 2 1 1 0\nrun=CustomShaderClearedGroups\n";
		config << "[ResourceGroupsFive]\ntype=Buffer\nformat=R32G32B32A32_UINT\ndata=05000000010000000100000000000000\n"
			"[ResourceGroupsEleven]\ntype=Buffer\nformat=R32G32B32A32_UINT\ndata=0b000000010000000100000000000000\n"
			"[CommandListClearAndCopy]\nclear=ResourceCount\nclear=ResourceClearGroups 3 1 1 0\nrun=CustomShaderClearedGroups\n"
			"ResourceClearGroups=copy ResourceGroupsFive\nResourceClearGroups=copy ResourceGroupsEleven\nrun=CustomShaderClearedGroups\n"
			"reset_per_frame_limits=ResourceClearGroups\nResourceClearGroups=copy ResourceGroupsEleven\nrun=CustomShaderClearedGroups\n";
		config << "[CommandListIndirect]\nrun=CustomShaderWriteArgs\nResourceAlias=ref ResourceGpuArgs\n"
			"ResourceSaved=copy ResourceGpuArgs\nrun=CustomShaderGpu\nrun=CustomShaderGpu\nrun=CustomShaderSnapshot\n"
			"run=CustomShaderUpload\nrun=CustomShaderZero\n"
			"[ShaderOverrideIndirect]\nhash=" << std::hex << DX12ModHashShaderBytecode(caller->GetBufferPointer(), caller->GetBufferSize()) <<
			"\nrun=CommandListIndirect\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load named indirect dispatch commands");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_ROOT_SIGNATURE_DESC empty{};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&empty, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC spec{};
	spec.pRootSignature = root.Get();
	spec.CS = {caller->GetBufferPointer(), caller->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&spec, IID_PPV_ARGS(&pipeline)));
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	commands.list->SetPipelineState(pipeline.Get());
	commands.list->SetComputeRootSignature(root.Get());
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const auto run = [&](const wchar_t *name) {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, native, name, &result, &pending);
	};
	Require(run(L"CommandListIndirect"), "issue an upload and a GPU-written indirect dispatch from the draw executor");
	Require(run(L"CustomShaderZero"), "zero groups are a valid GPU no-op");
	for (const auto name : {L"CustomShaderUnaligned", L"CustomShaderShort", L"CustomShaderEmpty", L"CustomShaderMissing"})
		Require(!run(name), "invalid arguments suppress their dispatch");
	auto *loaded = EnsureLoadedResourceForPreSkin(device, L"ResourceCount");
	Require(loaded && loaded->uavResource, "publish the counter output");
	const auto result = Buffer(device, D3D12_HEAP_TYPE_READBACK, 4 * sizeof(UINT));
	const auto read = [&](UINT offset) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {loaded->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(result.Get(), offset, loaded->uavResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
	};
	read(0);
	// Clear the counter so the previous draw result cannot mask a missing dispatch hook.
	Require(run(L"CustomShaderWriteArgs"), "clear the result before the wrapped game Dispatch");
	commands.list->Dispatch(1, 1, 1);
	read(sizeof(UINT));
	Require(run(L"CommandListClearGroups"), "clear and consume the same live argument buffer twice");
	read(2 * sizeof(UINT));
	Require(run(L"CommandListClearAndCopy"), "execute UAV clear, limited copies and reset in the same frame");
	read(3 * sizeof(UINT));
	Check(commands.list->Close());
	std::ofstream(ini) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(ini.c_str()), "drop the mod generation before submitting indirect work");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	for (int replay = 0; replay < 2; ++replay) {
		commands.Submit(queue.Get());
		Drain(device, queue.Get());
		void *mapped = nullptr;
		const D3D12_RANGE bytes{0, 4 * sizeof(UINT)}, noWrite{};
		Check(result->Map(0, &bytes, &mapped));
		std::array<UINT, 4> counts{};
		std::memcpy(counts.data(), mapped, sizeof(counts));
		result->Unmap(0, &noWrite);
		if (counts != std::array<UINT, 4>{42, 42, 8, 19})
			fprintf(stderr, "indirect GPU counts: draw=%u, dispatched=%u, cleared=%u, limited=%u\n", counts[0], counts[1], counts[2], counts[3]);
		Require(counts[3] == 3 + 5 + 11, "indirect dispatches see the cleared value, first allowed copy and copy after reset");
		Require(counts[2] == 8, "both aliased clears feed the next indirect dispatch on each replay");
		Require(counts[0] == 42 && counts[1] == 42, "both paths dispatch twice from GPU arguments, once from their copy and once from upload");
	}
	TestNamedBufferStore(device, wrapped, ini, counter, root.Get(), pipeline.Get(),
		DX12ModHashShaderBytecode(caller->GetBufferPointer(), caller->GetBufferSize()));
	TestBoundBufferStore(device, wrapped, ini, counter, caller);
	TestGraphicsBufferStore(device, wrapped, ini);
}

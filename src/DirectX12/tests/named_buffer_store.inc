void TestNamedBufferStore(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	const std::filesystem::path &counter, ID3D12RootSignature *root, ID3D12PipelineState *caller, UINT64 hash)
{
	auto file = ini;
	file.replace_extension(L".store.buf");
	const auto writeValues = [&](float value) {
		const std::array words{1.25f, value, -17.f};
		std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char *>(words.data()), sizeof(words));
	};
	writeValues(3.5f);
	constexpr char source[] = "float4 main(uint id:SV_VertexID):SV_Position{return float4(id,0,0,1);}";
	ComPtr<ID3DBlob> vertex;
	Check(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vertex, nullptr));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &graphics);
	graphics.pRootSignature = root;
	graphics.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
	graphics.NumRenderTargets = 0;
	graphics.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
	ComPtr<ID3D12PipelineState> drawPipeline;
	Check(wrapped->CreateGraphicsPipelineState(&graphics, IID_PPV_ARGS(&drawPipeline)));
	{
		std::ofstream config(ini);
		config << "[Constants]\nglobal $groups=0\nglobal $edge=9\nglobal locked $locked=11\nglobal $untouched=19\nglobal $initial=0\n"
			"[ResourceStoreFile]\ntype=Buffer\nformat=R32_UINT\nfilename=" << file.filename().string() <<
			"\n"
			"[ResourceStoreInit]\ntype=RWBuffer\nformat=R32_FLOAT\ndata=000088c1\n"
			"[ResourceSave]\ntype=Buffer\nformat=R32_UINT\ndata=00004040\n"
			"[ResourceAlias]\n[ResourceEmpty]\n"
			"[ResourceStoreCount]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n"
			"[CommandListStore]\nResourceAlias=ref ResourceStoreFile\nlocal $current=-1\n"
			"store=$current, ResourceAlias, 1.75\n$groups=$current\n"
			"store=$edge, ResourceStoreFile, 3\nstore=$locked, ResourceStoreFile, random(1)\n"
			"store=$untouched, ResourceStoreFile, -0.5\n"
			"store=$untouched, ResourceStoreFile, inf\n"
			"store=$untouched, ResourceStoreFile, 1e30\n"
			"store=$untouched, ResourceStoreFile, random(1)+$missing_index\n"
			"store=$untouched, ResourceEmpty, 0\nstore=$untouched, ResourceMissing, 0\n"
			"store=$undeclared, ResourceStoreFile, random(1)\nResourceAlias=ref ResourceStoreInit\n"
			"store=$initial, ResourceAlias, 0\nclear=ResourceStoreCount\n"
			"store=$untouched, ResourceStoreCount, 0\nResourceSave=copy ResourceStoreCount\n"
			"store=$untouched, ResourceSave, 0\nrun=CustomShaderStoreCounter\n"
			"[CustomShaderStoreCounter]\ncs=" << counter.filename().string() <<
			"\ncs-u0=ResourceStoreCount\ndispatch=$groups,1,1\n"
			"[ShaderOverrideStore]\nhash=" << std::hex << hash << "\nrun=CommandListStore\n"
			"[ShaderOverrideStoreDraw]\nhash=" << DX12ModHashShaderBytecode(vertex->GetBufferPointer(), vertex->GetBufferSize()) <<
			"\nrun=CommandListStore\nhandling=skip\n";
	}
	const auto reload = [&] {
		Require(DX12ModRuntimeLoad(ini.c_str()), "load scalar Store commands");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	reload();
	const auto result = Buffer(device, D3D12_HEAP_TYPE_READBACK, 4 * sizeof(UINT));
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto record = [&](List &commands, unsigned index, float expected) {
		commands.list->SetComputeRootSignature(root);
		MigotoCommandVmUtils::SetGlobal(L"$groups", -36);
		const auto samples = GetExpressionRandomSampleCount();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		if (index == 2) {
			commands.list->SetPipelineState(caller);
			commands.list->Dispatch(1, 1, 1);
		} else {
			commands.list->SetGraphicsRootSignature(root);
			commands.list->SetPipelineState(drawPipeline.Get());
			commands.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			commands.list->DrawInstanced(3, 1, 0, 0);
		}
		const auto variable = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
		bool missing = false;
		MigotoCommandVmUtils::LookupVariable({}, L"$undeclared", nullptr, &missing);
		const bool correct = variable(L"$groups") == expected && variable(L"$untouched") == 19 &&
			variable(L"$locked") == 11 && variable(L"$edge") == 0 && variable(L"$initial") == -17 && missing &&
			GetExpressionRandomSampleCount() == samples;
		if (!correct)
			fprintf(stderr, "Store[%u] groups=%g expected=%g untouched=%g locked=%g edge=%g initial=%g undeclared=%d\n",
				index, variable(L"$groups"), expected, variable(L"$untouched"), variable(L"$locked"), variable(L"$edge"), variable(L"$initial"), missing);
		Require(correct, "the next INI expression observes the current stored float and preserves rejected destinations");
		auto *count = EnsureLoadedResourceForPreSkin(device, L"ResourceStoreCount");
		Require(count && count->uavResource, "shader ran using the stored float");
		D3D12_RESOURCE_BARRIER transition{};
		transition.Transition = {count->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &transition);
		native->CopyBufferRegion(result.Get(), index * sizeof(UINT), count->uavResource, 0, sizeof(UINT));
		std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
		native->ResourceBarrier(1, &transition);
		Check(commands.list->Close());
	};
	List first(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), second(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT),
		third(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), fourth(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(first, 0, 3.5f);
	writeValues(7.25f);
	// The second recording still uses the currently resident resource. F10
	// replaces that resource before the previously recorded lists execute.
	record(second, 1, 3.5f);
	record(third, 2, 3.5f);
	reload();
	record(fourth, 3, 7.25f);
	for (auto *commands : {&first, &second, &third, &fourth})
		commands->Submit(queue.Get());
	Drain(device, queue.Get());
	const D3D12_RANGE range{0, 4 * sizeof(UINT)}, noWrite{};
	void *mapped = nullptr;
	Check(result->Map(0, &range, &mapped));
	std::array<UINT, 4> actual{};
	memcpy(actual.data(), mapped, sizeof(actual));
	result->Unmap(0, &noWrite);
	Require(actual == std::array<UINT, 4>{3, 3, 3, 7}, "WARP consumed the scalar immediately on each recording and after reload");
	std::filesystem::remove(file);
	TestNamedBufferDump(device, wrapped, ini, root, drawPipeline.Get(),
		DX12ModHashShaderBytecode(vertex->GetBufferPointer(), vertex->GetBufferSize()), caller, hash);
}

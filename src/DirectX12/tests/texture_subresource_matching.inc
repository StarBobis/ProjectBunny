// Reuse the same placed GPU address without rebinding its root descriptors.
void TestRootBufferByteWidth(ID3D12Device *wrapped, ID3D12PipelineState *pipeline, ID3D12Resource *upload)
{
	using Kind = Bunny::CommandListTargetKind;
	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline);
	auto *list = recording.list.Get();
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	D3D12_ROOT_PARAMETER roots[3]{};
	roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	roots[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	for (auto &root : roots) {
		root.Descriptor.ShaderRegister = 3;
		root.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}
	const D3D12_ROOT_SIGNATURE_DESC layout{3, roots};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> signature;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)));
	list->SetGraphicsRootSignature(signature.Get());

	D3D12_HEAP_DESC heapDesc{};
	heapDesc.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> heap;
	Check(wrapped->CreateHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto placed = [&](ID3D12Heap *owner, UINT64 width, bool writable) {
		auto desc = upload->GetDesc();
		desc.Width = width;
		desc.Flags = writable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> resource;
		Check(wrapped->CreatePlacedResource(owner, 0, &desc, writable ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
			IID_PPV_ARGS(&resource)));
		return resource;
	};
	const auto expect = [&](Kind kind, bool expected, std::wstring_view name = L"TextureOverrideRootBytes") {
		const Bunny::CommandListTarget target{kind, Bunny::CommandListShaderStage::Pixel, 3};
		std::vector<DX12TextureOverrideMatch> matches;
		const bool found = FindTargetTextureOverride(native, {}, target, 3, 0, 1, 0, 0, 0, &matches);
		Require(found == expected, "root buffer matches the currently tracked allocation");
		if (expected)
			Require(matches.size() == 1 && matches.front().config->originalSection == name &&
				!matches.front().hasThisSrvTarget && matches.front().thisSrvBinding.rootDescriptor,
				"root byte-width match preserves the GPU address without a table descriptor");
	};
	expect(Kind::ShaderResource, false);
	auto resource = placed(heap.Get(), 256, true);
	const auto address = resource->GetGPUVirtualAddress();
	DX12BufferResourceSummary allocation{};
	Require(DX12ResolveTrackedBufferResourceByGpuVa(address + 32, 1, &allocation) &&
		allocation.resourceOffset == 32 && allocation.hasResourceDesc && allocation.resourceDesc.Width == 256,
		"root address resolves to the interior of the placed buffer");
	DX12BufferResourceSummary previousHashInput{};
	previousHashInput.hasResourceDesc = true;
	previousHashInput.resourceDesc = allocation.resourceDesc;
	const auto previousHash = DX12HashBufferResourceView(&previousHashInput, address + 32, 224);
	list->SetGraphicsRootShaderResourceView(0, address + 32);
	list->SetGraphicsRootConstantBufferView(1, address);
	list->SetGraphicsRootUnorderedAccessView(2, address + 32);
	for (Kind kind : {Kind::ShaderResource, Kind::ConstantBuffer, Kind::UnorderedAccessView})
		expect(kind, true);
	auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
	const auto before = GetGraphicsSrvCacheKey(*runtime, true);
	Require(DX12ResolveTrackedBufferResourceByGpuVa(address + 32, 1, &allocation) &&
		DX12HashBufferResourceView(&allocation, address + 32, 224) == previousHash,
		"dimension matching preserves the historical placed buffer hash");
	resource.Reset();
	resource = placed(heap.Get(), 512, true);
	Require(resource->GetGPUVirtualAddress() == address, "placed buffer reuses the same heap range");
	const auto after = GetGraphicsSrvCacheKey(*runtime, true);
	Require(before.rootSerial == after.rootSerial && before.bufferRangeGeneration != after.bufferRangeGeneration,
		"range replacement invalidates cached matches with unchanged root parameters");
	for (Kind kind : {Kind::ShaderResource, Kind::ConstantBuffer, Kind::UnorderedAccessView})
		expect(kind, false);
	list->SetGraphicsRootShaderResourceView(0, upload->GetGPUVirtualAddress());
	expect(Kind::ShaderResource, true, L"TextureOverrideUpload");
	list->SetGraphicsRootConstantBufferView(1, upload->GetGPUVirtualAddress());
	expect(Kind::ConstantBuffer, true, L"TextureOverrideUpload");
	heapDesc.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	ComPtr<ID3D12Heap> uploadHeap;
	Check(wrapped->CreateHeap(&heapDesc, IID_PPV_ARGS(&uploadHeap)));
	const auto staged = placed(uploadHeap.Get(), 256, false);
	const auto stagedAddress = staged->GetGPUVirtualAddress();
	list->SetGraphicsRootShaderResourceView(0, stagedAddress + 32);
	expect(Kind::ShaderResource, true, L"TextureOverrideUpload");
	Check(list->Close());
}

// Probe the same bound native SRV through both runtime lookup paths. The
// restricted views expose one mip (and one slice for arrays) of a larger resource.
void TestTextureSubresourceMatching(ID3D12Device *device, ID3D12Device *wrapped,
	ID3D12PipelineState *pipeline, ID3D12RootSignature *root, UINT64 shaderHash)
{
	const auto path = std::filesystem::current_path() /
		(L"texture-subresources-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(path);
		ini << "[ShaderOverrideSubresourceProbe]\nhash=" << std::hex << shaderHash << "\nchecktextureoverride=ps-t3\n"
			"[TextureOverrideArray1D]\nmatch_type=Texture1D\nmatch_array=16\nmatch_mips=4\n"
			"[TextureOverrideArray2D]\nmatch_type=Texture2D\nmatch_array=width / 2\nmatch_mips=3\n"
			"[TextureOverrideVolume]\nmatch_depth=height * 4\nmatch_mips=4\n"
			"[TextureOverrideDynamic]\nmatch_type=Texture2D\nmatch_array=res_width / 2\n"
			"[TextureOverrideNotFourLayers]\nmatch_array=! 4\n"
			"[TextureOverrideNotFourDeep]\nmatch_depth=! 4\n"
			"[TextureOverrideOneMip]\nmatch_mips=1\n"
			"[TextureOverrideMultiMip]\nmatch_mips=> 1\n"
			"[TextureOverrideImpossible]\nmatch_depth=! 4\nmatch_array=! 4\n"
			"[TextureOverrideMalformed]\nmatch_mips=3\nmatch_array=width *\n"
			"[TextureOverrideExact]\nhash=5a0182ad\nmatch_mips=37\nmatch_format=R32_FLOAT\n";
	}
	Require(DX12ModRuntimeLoad(path.c_str()), "load resource depth, layer and mip rules");
	std::filesystem::remove(path);
	DX12ModRefreshRuntimeStateAfterReload();
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	commands.list->SetGraphicsRootSignature(root);
	ID3D12DescriptorHeap *heaps[]{heap.Get()};
	commands.list->SetDescriptorHeaps(1, heaps);
	commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
	auto snapshot = SnapshotCommandExecutionRuntimeShared();
	std::vector<DX12ResolvedGraphicsSrvBinding> resolved;
	const UINT descriptorStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const auto writeSrv = [&](ID3D12DescriptorHeap *destination, UINT slot, ID3D12Resource *resource, D3D12_SHADER_RESOURCE_VIEW_DESC view) {
		auto handle = destination->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += SIZE_T(slot) * descriptorStride;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		wrapped->CreateShaderResourceView(resource, &view, handle);
	};
	const auto bind = [&](ID3D12Resource *resource, D3D12_SHADER_RESOURCE_VIEW_DESC view) {
		writeSrv(heap.Get(), 0, resource, view);
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		Require(DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(native, false,
			D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, &bindings) && bindings.size() == 1,
			"resolve the game descriptor after replacing its heap slot");
		ResolveGraphicsSrvBindings(true, native, device, bindings, &resolved);
	};
	const auto expect = [&](std::initializer_list<std::wstring_view> names, bool exact = false) {
		std::vector<std::wstring_view> expected(names);
		std::sort(expected.begin(), expected.end());
		const auto verify = [&](bool found, const std::vector<DX12TextureOverrideMatch> &matches) {
			Require(found == !expected.empty(), "subresource candidate availability");
			if (exact)
				Require(!matches.empty() && matches.front().config->originalSection == L"TextureOverrideExact",
					"an exact resource hash takes precedence over descriptor rules");
			std::vector<std::wstring_view> actual;
			for (const auto &hit : matches)
				actual.emplace_back(hit.config->originalSection);
			std::sort(actual.begin(), actual.end());
			Require(actual == expected, "subresource rules use the base texture's applicable fields");
		};
		std::vector<DX12TextureOverrideMatch> matches;
		bool found = FindTargetTextureOverride(native, {}, target, 3, 0, 1, 0, 0, 0, &matches);
		verify(found, matches);
		found = FindDescriptorTextureOverridesFromResolvedBindings(snapshot.get(), target, resolved, 3, 0, 1, 0, 0, 0, &matches);
		verify(found, matches);
	};
	const auto texture = [&](D3D12_RESOURCE_DIMENSION type, UINT width, UINT height, UINT16 slices, UINT16 mips,
		DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SAMPLE_DESC samples = {1, 0},
		D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
		D3D12_HEAP_PROPERTIES properties{};
		properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = type;
		desc.Width = width;
		desc.Height = height;
		desc.DepthOrArraySize = slices;
		desc.MipLevels = mips;
		desc.Format = format;
		desc.SampleDesc = samples;
		desc.Flags = flags;
		if (samples.Count > 1)
			desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> result;
		Check(wrapped->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&result)));
		return result;
	};

	const auto previousResolution = DX12GetTextureMatchResolution();
	DX12SetTextureMatchResolution(8, 8);
	const auto line = texture(D3D12_RESOURCE_DIMENSION_TEXTURE1D, 8, 1, 16, 0);
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
	view.Texture1DArray = {1, 1, 2, 1};
	bind(line.Get(), view);
	expect({L"TextureOverrideArray1D", L"TextureOverrideNotFourLayers", L"TextureOverrideMultiMip"});

	const auto image = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 4, 4, 3);
	const auto imageDesc = image->GetDesc();
	Require(DX12CacheTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(image.Get()), 0x5a0182ad, &imageDesc, "audit"),
		"seed exact hash for the array precedence case");
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 1, 2, 1};
	bind(image.Get(), view);
	expect({L"TextureOverrideExact", L"TextureOverrideArray2D", L"TextureOverrideDynamic", L"TextureOverrideMultiMip"}, true);
	DX12SetTextureMatchResolution(6, 8);
	expect({L"TextureOverrideExact", L"TextureOverrideArray2D", L"TextureOverrideMultiMip"}, true);
	DX12SetTextureMatchResolution(8, 8);
	expect({L"TextureOverrideExact", L"TextureOverrideArray2D", L"TextureOverrideDynamic", L"TextureOverrideMultiMip"}, true);

	const auto volume = texture(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 4, 2, 8, 0);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
	view.Texture3D = {2, 1};
	bind(volume.Get(), view);
	expect({L"TextureOverrideVolume", L"TextureOverrideNotFourDeep", L"TextureOverrideMultiMip"});

	const auto flat = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, 1, 1);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D = {0, 1};
	bind(flat.Get(), view);
	expect({L"TextureOverrideOneMip", L"TextureOverrideNotFourLayers"});
	const auto buffer = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 256);
	view = {};
	view.Format = DXGI_FORMAT_R32_UINT;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Buffer.NumElements = 64;
	bind(buffer.Get(), view);
	expect({});

	const auto loadFormats = [&](const char *rules, bool shouldWarn, const char *slots = "ps-t3", const char *checks = "") {
		std::ofstream ini(path);
		ini << "[Rendering]\ndraw_has_override_slots=" << slots << "\n[ShaderOverrideFormatProbe]\nhash=" << std::hex << shaderHash
			<< "\n$format_gate=draw_has_override\n" << checks << rules;
		ini.close();
		bool warned = false;
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, &warned) && warned == shouldWarn,
			"resource format diagnostics distinguish UNKNOWN from an unrecognised spelling");
		std::filesystem::remove(path);
		DX12ModRefreshRuntimeStateAfterReload();
		snapshot = SnapshotCommandExecutionRuntimeShared();
		commands.list->SetPipelineState(pipeline);
		commands.list->SetGraphicsRootSignature(root);
		commands.list->SetDescriptorHeaps(1, heaps);
		commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	};
	const auto drawGate = [&](bool expected, bool checkCommands = false) {
		MigotoCommandVmUtils::SetGlobal(L"$format_gate", -1);
		const auto callbacks = RecordingDrawCallbacks();
		DX12WrapperRuntimeUtils::DrawInstanced(native, DX12CommandListRuntime::GetStatePtrFast(native),
			3, 1, 0, 0, callbacks.drawInstanced, DX12HotPathState::SourceState::Capture().BuildHookWorkFlags());
		const double actual = MigotoCommandVmUtils::LookupVariable({}, L"$format_gate");
		if (actual != double(expected))
			fprintf(stderr, "format draw gate expected %d, got %.0f\n", expected, actual);
		Require(actual == double(expected),
			"draw_has_override uses the resource format after rebinding the same descriptor slot");
		if (checkCommands)
			Require(MigotoCommandVmUtils::LookupVariable({}, L"$format_visits") == double(expected),
				"checktextureoverride runs only matching commands across both slots");
	};
	const auto priorityOrder = [&](int initial, const char *firstSetting, unsigned expected, bool warned = false) {
		const std::string rules = "[Constants]\nglobal $rank=" + std::to_string(initial) +
			"\nglobal $priority_order=0\n[TextureOverrideVariable]\nmatch_width=8\nmatch_priority=\nmatch_priority=" +
			firstSetting + "\nmatch_priority=99\n$priority_order=$priority_order*10+1\n"
			"[TextureOverrideHigh]\nmatch_width=8\nmatch_priority=1\n$priority_order=$priority_order*10+3\n"
			"[TextureOverrideLow]\nmatch_width=8\nmatch_priority=-1\n$priority_order=$priority_order*10+2\n";
		loadFormats(rules.c_str(), warned, "ps-t3", "checktextureoverride=ps-t3\n");
		view = {};
		view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray = {0, 1, 0, 1};
		bind(image.Get(), view);
		MigotoCommandVmUtils::SetGlobal(L"$rank", -initial);
		drawGate(true);
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$priority_order") == expected,
			"checktextureoverride executes priorities from the first nonempty load-time integer setting");
	};
	priorityOrder(-5, "$rank / 2", 123);
	priorityOrder(5, "$rank / 2", 231);
	priorityOrder(5, "draw_type", 213, true);

	loadFormats("[TextureOverrideFourSamples]\nmatch_msaa=width / 2\nmatch_width=8\nmatch_msaa_quality=0\n"
		"[TextureOverrideHigherQuality]\nmatch_msaa_quality=> 0\n"
		"[TextureOverrideSingleSample]\nmatch_msaa=1\nmatch_msaa_quality=! 1\n", false);
	view = {};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 1, 2, 1};
	bind(image.Get(), view);
	expect({L"TextureOverrideSingleSample"});
	drawGate(true);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
	view.Texture1DArray = {0, 1, 0, 1};
	bind(line.Get(), view);
	expect({});
	drawGate(false);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
	view.Texture3D = {0, 1};
	bind(volume.Get(), view);
	expect({});
	D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{DXGI_FORMAT_R8G8B8A8_UNORM, 4};
	Check(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality)));
	Require(quality.NumQualityLevels != 0, "WARP supports four-sample RGBA8 textures");
	const auto msaa = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 4, 1, 1, quality.Format, {4, 0});
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
	view.Texture2DMS = {};
	bind(msaa.Get(), view);
	expect({L"TextureOverrideFourSamples"});
	// WARP advertises one indexed level but also supports the standard sample pattern.
	constexpr UINT standardQuality = static_cast<UINT>(D3D12_STANDARD_MULTISAMPLE_PATTERN);
	const auto standard = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 4, 1, 1, quality.Format, {4, standardQuality});
	Require(standard->GetDesc().SampleDesc.Quality == standardQuality, "actual allocation retains the standard sample pattern");
	bind(standard.Get(), view);
	expect({L"TextureOverrideHigherQuality"});
	loadFormats("[TextureOverrideTypeless]\nmatch_format=dXgI_FoRmAt_R8G8B8A8_TyPeLeSs\n"
		"[TextureOverrideNumeric]\nmatch_format=27\nmatch_width=2\n"
		"[TextureOverrideView]\nmatch_format=R8G8B8A8_UNORM_SRGB\n"
		"[TextureOverrideUnknown]\nmatch_format=UNKNOWN\n", false);
	const auto typeless = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS);
	const auto typed = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 2, 1, 1, 1);
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D.MipLevels = 1;
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	bind(typeless.Get(), view);
	expect({L"TextureOverrideTypeless", L"TextureOverrideNumeric"});
	drawGate(true);
	bind(typed.Get(), view);
	expect({});
	drawGate(false);
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	bind(typeless.Get(), view);
	expect({L"TextureOverrideTypeless", L"TextureOverrideNumeric"});
	drawGate(true);

	const auto loadFilter = [&](const char *rules, bool expectWarning = false) {
		std::ofstream ini(path);
		ini << "[Constants]\nglobal $base_index=3\nglobal $filter_value=9\nglobal $vertex_filter=9\n"
			"global $filter_commands=0\nglobal $candidate=-1\nglobal $unbound=-1\n[ShaderOverrideFilterProbe]\nhash=" << std::hex << shaderHash <<
			"\nrun=CommandListReadFilter\n[CommandListReadFilter]\npre $filter_value=PS-t3\n$vertex_filter=vs-t3\n"
			"$candidate=ps-t3->tocandidate\n$unbound=ps-t3 === -0.0\n" << rules;
		ini.close();
		bool warned = false;
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, &warned) && warned == expectWarning, "reload bound texture filters");
		std::filesystem::remove(path);
		DX12ModRefreshRuntimeStateAfterReload();
		commands.list->SetPipelineState(pipeline);
		commands.list->SetGraphicsRootSignature(root);
		commands.list->SetDescriptorHeaps(1, heaps);
		commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	};
	const auto readFilter = [&](ID3D12Resource *resource, double expected, bool candidate, UINT vertices = 3) {
		writeSrv(heap.Get(), 0, resource, view);
		MigotoCommandVmUtils::SetGlobal(L"$filter_value", 91);
		MigotoCommandVmUtils::SetGlobal(L"$vertex_filter", 92);
		const auto callbacks = RecordingDrawCallbacks();
		DX12WrapperRuntimeUtils::DrawInstanced(native, DX12CommandListRuntime::GetStatePtrFast(native),
			vertices, 1, 0, 0, callbacks.drawInstanced, DX12HotPathState::SourceState::Capture().BuildHookWorkFlags());
		const double ps = MigotoCommandVmUtils::LookupVariable({}, L"$filter_value");
		const double vs = MigotoCommandVmUtils::LookupVariable({}, L"$vertex_filter");
		if (ps != expected || std::signbit(ps) != std::signbit(expected) || vs != 0 || !std::signbit(vs))
			fprintf(stderr, "texture filter expected %a, PS %a, vertex (invisible binding) %a\n", expected, ps, vs);
		Require(ps == expected && std::signbit(ps) == std::signbit(expected) && vs == 0 && std::signbit(vs),
			"shader override reads the current texture filter and preserves the sign of zero");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$candidate") == double(candidate) &&
			MigotoCommandVmUtils::LookupVariable({}, L"$unbound") == double(expected == 0 && std::signbit(expected)),
			"membership is independent of filter value and bitwise comparison distinguishes signed zero");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$filter_commands") == 0,
			"reading an index does not execute matched texture commands");
	};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	// The only binding consumer is the expression in a named list. No checktextureoverride or draw gate enables tracking.
	loadFilter("[TextureOverrideType]\nmatch_format=R8G8B8A8_TYPELESS\n$filter_commands=1\n");
	readFilter(typeless.Get(), 1, true);
	readFilter(typed.Get(), +0.0, false);
	readFilter(nullptr, -0.0, false);
	loadFilter("[TextureOverrideExact]\nhash=5a0182ad\nmatch_priority=90\nfilter_index=22\n"
		"[TextureOverrideFuzzya]\nmatch_width=8\nmatch_vertex_count=3\nmatch_priority=-7\nfilter_index=$base_index/2\nfilter_index=99\n"
		"[TextureOverrideFuzzyZ]\nmatch_width=8\nmatch_vertex_count=3\nmatch_priority=-7\nfilter_index=16\n"
		"[TextureOverrideDefault]\nmatch_width=8\nmatch_priority=20\nfilter_index=3.402823466e38\n");
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {0, 1, 0, 1};
	readFilter(image.Get(), 1.5, true);
	readFilter(image.Get(), 22, true, 4);
	loadFilter("[TextureOverrideReloaded]\nmatch_width=8\nfilter_index=-0.0\n");
	readFilter(image.Get(), -0.0, true);
	loadFilter("[TextureOverrideZero]\nmatch_width=8\nfilter_index=0\n");
	readFilter(image.Get(), +0.0, true);
	loadFilter("[TextureOverrideInvalid]\nmatch_width=8\nfilter_index=draw_type\n", true);
	readFilter(image.Get(), 1, true);
	bool window = false;
	Require(!MigotoCommandVmUtils::ValidKeyCondition(L"ps-t3", {}, window) &&
		!MigotoCommandVmUtils::ReadStaticIniExpression(L"ps-t3") &&
		MigotoCommandVmUtils::ExpressionParser::BindingProperties(L"ps-t128") == 0 &&
		std::isnan(MigotoCommandVmUtils::EvaluateExpression({}, L"ps-t3")),
		"texture indices require a runtime graphics context and valid SRV registers");
	view = {};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D.MipLevels = 1;

	// A hash rule enables the cross-draw resolved SRV cache. The matching
	// resource starts in the second slot, and both slots retain their GPU handles.
	loadFormats("[TextureOverrideTypedProbe]\nmatch_format=R8G8B8A8_TYPELESS\n$format_visits=$format_visits+1\n"
		"[TextureOverrideUnrelatedHash]\nhash=00aabbcc\n", false, "ps-t[3:4]",
		"$format_visits=0\nchecktextureoverride=ps-t3\nchecktextureoverride=ps-t4\n");
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	bind(typed.Get(), view);
	writeSrv(heap.Get(), 1, nullptr, view);
	drawGate(false, true);
	writeSrv(heap.Get(), 1, typeless.Get(), view);
	drawGate(true, true);
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
	const auto stable = GetGraphicsSrvCacheKey(*runtime);
	Require(runtime->resolvedGraphicsSrvs.valid && runtime->resolvedGraphicsSrvs.key == stable,
		"physical match publishes the full hashed table for re-use");
	drawGate(true, true);
	Require(GetGraphicsSrvCacheKey(*runtime) == stable, "a repeated draw reuses the unchanged table");
	writeSrv(heap.Get(), 1, typed.Get(), view);
	Require(GetGraphicsSrvCacheKey(*runtime) != stable, "rewriting one watched slot invalidates resolved hashes");
	drawGate(false, true);
	writeSrv(heap.Get(), 0, typeless.Get(), view);
	drawGate(true, true);

	ComPtr<ID3D12DescriptorHeap> alternate;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&alternate)));
	writeSrv(alternate.Get(), 0, typed.Get(), view);
	writeSrv(alternate.Get(), 1, typed.Get(), view);
	ID3D12DescriptorHeap *otherHeaps[]{alternate.Get()};
	commands.list->SetDescriptorHeaps(1, otherHeaps);
	commands.list->SetGraphicsRootDescriptorTable(0, alternate->GetGPUDescriptorHandleForHeapStart());
	drawGate(false, true);
	auto *oldHeap = runtime->cbvSrvUavHeap;
	const auto firstIncarnation = GetGraphicsSrvCacheKey(*runtime);
	// Force same-address recreation through the production heap-registration
	// path. WARP's allocator is free to return a different address on Release.
	void *sameAddress = oldHeap;
	DX12ResourceTrackerHookRuntime::RecordCreatedDescriptorHeap(S_OK, device, &heapDesc, &sameAddress);
	writeSrv(alternate.Get(), 0, typed.Get(), view);
	writeSrv(alternate.Get(), 1, typeless.Get(), view);
	const auto secondIncarnation = GetGraphicsSrvCacheKey(*runtime);
	Require(firstIncarnation.heap == secondIncarnation.heap &&
		firstIncarnation.heapVersion == secondIncarnation.heapVersion &&
		firstIncarnation.heapLifetimeSerial != secondIncarnation.heapLifetimeSerial,
		"the recreated heap has the same address and write count but a distinct lifetime");
	drawGate(true, true);
	commands.list->SetDescriptorHeaps(1, heaps);
	commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	drawGate(true, true);

	loadFormats("[TextureOverrideBadOnly]\nmatch_format=RGAB_BOGUS\n"
		"[TextureOverrideBadAndWidth]\nmatch_format=RGAB_BOGUS\nmatch_width=2\n"
		"[TextureOverrideEmptyOnly]\nmatch_format=\n"
		"[TextureOverrideUnknown]\nmatch_format=0\n", true);
	bind(typeless.Get(), view);
	expect({L"TextureOverrideBadOnly", L"TextureOverrideBadAndWidth"});
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	bind(flat.Get(), view);
	expect({L"TextureOverrideBadOnly"});
	const auto defaultBuffer = Buffer(wrapped, D3D12_HEAP_TYPE_DEFAULT);
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Format = DXGI_FORMAT_R32_UINT;
	view.Buffer.NumElements = 64;
	const auto checkBuffer = [&](ID3D12Resource *resource, bool allowed) {
		bind(resource, view);
		if (allowed)
			expect({L"TextureOverrideBadOnly"});
		else
			expect({});
		DX12ResolvedGraphicsSrvBinding logical;
		FillSyntheticBufferBinding(target, DX12WrapperRuntimeUtils::UnwrapResource(resource),
			std::string(DescriptorKind::SRV), 256, 4, &logical.binding, DXGI_FORMAT_R32_UINT);
		Require(FindDescriptorTextureOverridesFromResolvedBindings(snapshot.get(), target, {logical},
			3, 0, 1, 0, 0, 0, nullptr) == allowed, "logical buffer SRVs retain the same default usage constraint");
	};
	checkBuffer(defaultBuffer.Get(), true);
	checkBuffer(buffer.Get(), false);
	loadFormats("[TextureOverrideBytes]\nmatch_byte_width=256\n"
		"[TextureOverrideScreenBytes]\nmatch_byte_width=res_width * res_height * 4\n"
		"[TextureOverrideViewBytes]\nmatch_byte_width=16\n"
		"[TextureOverrideTextureWidth]\nmatch_byte_width=width\n"
		"[TextureOverrideNotZero]\nmatch_byte_width=! 0\n", false);
	view.Buffer.FirstElement = 4;
	view.Buffer.NumElements = 4;
	bind(defaultBuffer.Get(), view);
	expect({L"TextureOverrideBytes", L"TextureOverrideScreenBytes", L"TextureOverrideNotZero"});
	DX12ResolvedGraphicsSrvBinding logicalBuffer;
	FillSyntheticBufferBinding(target, DX12WrapperRuntimeUtils::UnwrapResource(defaultBuffer.Get()),
		std::string(DescriptorKind::SRV), 16, 4, &logicalBuffer.binding, DXGI_FORMAT_R32_UINT);
	std::vector<DX12TextureOverrideMatch> logicalMatches;
	Require(FindDescriptorTextureOverridesFromResolvedBindings(snapshot.get(), target, {logicalBuffer},
		3, 0, 1, 0, 0, 0, &logicalMatches) && logicalMatches.size() == 3 &&
		logicalBuffer.binding.descriptor.resourceDesc.Width == 256 && logicalBuffer.binding.descriptor.viewSize == 16,
		"logical buffer preserves both the allocation extent and the independent SRV window");
	bind(buffer.Get(), view);
	expect({});
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.Texture2D = {0, 1};
	bind(flat.Get(), view);
	expect({});
	// Exercise the production predicate on a large descriptor without allocating 4 GiB on WARP.
	auto large = defaultBuffer->GetDesc();
	large.Width = (UINT64{1} << 32) + 256;
	Bunny::TextureDimensionMatch largeMatch;
	largeMatch.byteWidth.op = migoto::FuzzyMatchOp::EQUAL;
	largeMatch.byteWidth.val = 256;
	Require(!largeMatch.Matches(large, 0), "buffer byte width never wraps to a smaller equality");
	largeMatch.byteWidth.op = migoto::FuzzyMatchOp::GREATER;
	largeMatch.byteWidth.val = UINT32_MAX;
	Require(largeMatch.Matches(large, 0), "large buffer orders above the largest DX11 literal");
	loadFormats("[TextureOverrideRootBytes]\nmatch_byte_width=256\n"
		"[TextureOverrideUpload]\nmatch_cpu_access_flags=+write -read\nmatch_usage=D3D11_USAGE_DYNAMIC\n"
		"[TextureOverrideViewTail]\nmatch_byte_width=224\n", false, "ps-t3",
		"checktextureoverride=ps-t3\nchecktextureoverride=ps-cb3\nchecktextureoverride=ps-u3\n");
	TestRootBufferByteWidth(wrapped, pipeline, buffer.Get());
	loadFormats("[TextureOverrideGpu]\nmatch_cpu_access_flags=0\n"
		"[TextureOverrideNoRead]\nmatch_cpu_access_flags=-READ\n"
		"[TextureOverrideUpload]\nmatch_usage=2\nmatch_cpu_access_flags=WrItE\nmatch_byte_width=256\n"
		"[TextureOverrideUploadMask]\nmatch_cpu_access_flags=0x10000 / 0x30000\nmatch_usage=dynamic\n"
		"[TextureOverrideEmptyDynamic]\nmatch_usage=dynamic\nmatch_cpu_access_flags=\n"
		"[TextureOverrideRead]\nmatch_usage=dynamic\nmatch_cpu_access_flags=+read\n"
		"[TextureOverrideTexture]\nmatch_usage=dynamic\nmatch_type=Texture2D\n"
		"[TextureOverrideWrongWidth]\nmatch_usage=dynamic\nmatch_byte_width=16\n", false);
	view = {};
	view.Format = DXGI_FORMAT_R32_UINT;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Buffer.NumElements = 4;
	bind(defaultBuffer.Get(), view);
	expect({L"TextureOverrideGpu", L"TextureOverrideNoRead"});
	bind(buffer.Get(), view);
	expect({L"TextureOverrideUpload", L"TextureOverrideUploadMask", L"TextureOverrideEmptyDynamic"});
	loadFormats("[TextureOverrideUpload]\nmatch_usage=dynamic\nmatch_cpu_access_flags=+write\n$format_visits=$format_visits+1\n",
		false, "ps-t3", "$format_visits=0\nchecktextureoverride=ps-t3\n");
	drawGate(true, true);
	bind(defaultBuffer.Get(), view);
	drawGate(false, true);
	loadFormats("[TextureOverrideBad]\nmatch_vertex_count=3\nmatch_cpu_access_flags=+write -write\n"
		"[TextureOverrideUnknown]\nmatch_width=1\nmatch_cpu_access_flags=download\n"
		"[TextureOverrideExact]\nmatch_cpu_access_flags=broken\nhash=5a0182ad\n", true);
	Require(!snapshot->textureOverridesByVertexCount.contains(3),
		"invalid CPU access mask cannot broaden to a draw-count-only candidate");
	view = {};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 1, 2, 1};
	bind(image.Get(), view);
	expect({L"TextureOverrideExact"}, true);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D = {0, 1};
	bind(flat.Get(), view);
	expect({});
	loadFormats("[TextureOverrideDefault]\nmatch_usage=D3D11_USAGE_DEFAULT\n"
		"[TextureOverrideBufferType]\nmatch_type=D3D11_RESOURCE_DIMENSION_BUFFER\n"
		"[TextureOverrideLineType]\nmatch_type=Texture1D\n"
		"[TextureOverrideFlatType]\nmatch_type=Texture2D\n"
		"[TextureOverrideVolumeType]\nmatch_type=Texture3D\n"
		"[TextureOverrideUnsupportedUsage]\nmatch_usage=staging\n", false);
	view = {};
	view.Format = DXGI_FORMAT_R32_UINT;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Buffer.NumElements = 4;
	bind(defaultBuffer.Get(), view);
	expect({L"TextureOverrideDefault", L"TextureOverrideBufferType"});
	bind(buffer.Get(), view);
	expect({});
	view = {};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
	view.Texture1DArray = {0, 1, 0, 1};
	bind(line.Get(), view);
	expect({L"TextureOverrideDefault", L"TextureOverrideLineType"});
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D = {0, 1};
	bind(flat.Get(), view);
	expect({L"TextureOverrideDefault", L"TextureOverrideFlatType"});
	const auto textureDesc = flat->GetDesc();
	D3D12_HEAP_DESC textureHeap{};
	textureHeap.SizeInBytes = wrapped->GetResourceAllocationInfo(1, 1, &textureDesc).SizeInBytes;
	textureHeap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
	for (bool useDefault : {true, false}) {
		textureHeap.Properties = wrapped->GetCustomHeapProperties(1, D3D12_HEAP_TYPE_DEFAULT);
		if (useDefault) {
			textureHeap.Properties = {};
			textureHeap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		}
		ComPtr<ID3D12Heap> owner;
		ComPtr<ID3D12Resource> placed;
		Check(wrapped->CreateHeap(&textureHeap, IID_PPV_ARGS(&owner)));
		Check(wrapped->CreatePlacedResource(owner.Get(), 0, &textureDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
			nullptr, IID_PPV_ARGS(&placed)));
		bind(placed.Get(), view);
		if (useDefault)
			expect({L"TextureOverrideDefault", L"TextureOverrideFlatType"});
		else
			expect({});
		DX12ResolvedGraphicsSrvBinding logical;
		FillSyntheticTextureBinding(target, DX12WrapperRuntimeUtils::UnwrapResource(placed.Get()), view.Format, &logical.binding);
		Require(FindDescriptorTextureOverridesFromResolvedBindings(snapshot.get(), target, {logical},
			3, 0, 1, 0, 0, 0, nullptr) == useDefault, "named texture respects the actual heap usage");
	}
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
	view.Texture3D = {0, 1};
	bind(volume.Get(), view);
	expect({L"TextureOverrideDefault", L"TextureOverrideVolumeType"});

	// Reuse one SRV slot for textures with different creation capabilities.
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D.MipLevels = 1;
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	const auto targetTexture = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, 1, 1, view.Format, {1, 0},
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	const auto writableTexture = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, 1, 1, view.Format, {1, 0},
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto depthTexture = texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0},
		D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	loadFormats("[TextureOverrideColor]\nmatch_bind_flags=+ReNdEr_TaRgEt -depth_stencil\n"
		"[TextureOverrideWritable]\nmatch_bind_flags=0x80 / 0xe0\n"
		"[TextureOverrideDepth]\nmatch_bind_flags=+depth_stencil -unordered_access\n"
		"[TextureOverrideNoColor]\nmatch_bind_flags=-render_target\n"
		"[TextureOverrideAny]\nmatch_bind_flags=0x0 / 0x0\n", false);
	bind(targetTexture.Get(), view);
	expect({L"TextureOverrideColor", L"TextureOverrideAny"});
	bind(writableTexture.Get(), view);
	expect({L"TextureOverrideWritable", L"TextureOverrideNoColor", L"TextureOverrideAny"});
	bind(flat.Get(), view);
	expect({L"TextureOverrideNoColor", L"TextureOverrideAny"});
	view.Format = DXGI_FORMAT_R32_FLOAT;
	bind(depthTexture.Get(), view);
	expect({L"TextureOverrideDepth", L"TextureOverrideNoColor", L"TextureOverrideAny"});

	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Format = DXGI_FORMAT_R32_UINT;
	view.Buffer.NumElements = 4;
	bind(defaultBuffer.Get(), view);
	expect({L"TextureOverrideNoColor", L"TextureOverrideAny"});
	bind(buffer.Get(), view);
	expect({});
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Texture2D.MipLevels = 1;

	loadFormats("[TextureOverrideWrite]\nmatch_bind_flags=+unordered_access -depth_stencil\n$format_visits=$format_visits+1\n",
		false, "ps-t3", "$format_visits=0\nchecktextureoverride=ps-t3\n");
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	bind(writableTexture.Get(), view);
	drawGate(true, true);
	bind(targetTexture.Get(), view);
	drawGate(false, true);
	loadFormats("[TextureOverrideWrite]\nmatch_bind_flags=0x20 / 0xa0\n$format_visits=$format_visits+1\n",
		false, "ps-t3", "$format_visits=0\nchecktextureoverride=ps-t3\n");
	drawGate(true, true);

	loadFormats("[TextureOverrideUnknownBit]\nmatch_width=1\nmatch_bind_flags=+render_target -shader_resource\n"
		"[TextureOverrideExactField]\nmatch_width=1\nmatch_bind_flags=render_target\n"
		"[TextureOverrideUnknownMask]\nmatch_width=1\nmatch_bind_flags=0x20 / 0x28\n"
		"[TextureOverrideDuplicate]\nmatch_width=1\nmatch_bind_flags=+render_target -render_target\n"
		"[TextureOverrideImpossibleBits]\nmatch_width=1\nmatch_bind_flags=0x80 / 0x20\n"
		"[TextureOverrideMalformed]\nmatch_vertex_count=3\nmatch_bind_flags=0x20 / rubbish\n"
		"[TextureOverrideExact]\nhash=5a0182ad\nmatch_bind_flags=+vertex_buffer\n", true);
	Require(!snapshot->textureOverridesByVertexCount.contains(3),
		"an invalid bind mask must not register a draw-count-only override");
	bind(targetTexture.Get(), view);
	expect({});
	drawGate(false);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 1, 2, 1};
	bind(image.Get(), view);
	expect({L"TextureOverrideExact"}, true);
	// A valid hash wins regardless of the field order or the requested flags.
	loadFormats("[TextureOverrideExact]\nmatch_bind_flags=+render_target\nhash=5a0182ad\n", true);
	expect({L"TextureOverrideExact"}, true);
	DX12SetTextureMatchResolution(static_cast<UINT>(previousResolution >> 32), static_cast<UINT>(previousResolution));
	Check(commands.list->Close());
	Require(DX12GetDescriptorHeapVersion(oldHeap) != 0, "alternate heap version is live");
	alternate.Reset();
	Require(DX12GetDescriptorHeapVersion(oldHeap) == 0, "releasing a heap invalidates its cached version token");
}

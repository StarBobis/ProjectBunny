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
			"[TextureOverrideExact]\nhash=5a0182ad\nmatch_mips=37\n";
	}
	Require(DX12ModRuntimeLoad(path.c_str()), "load resource depth, layer and mip rules");
	std::filesystem::remove(path);
	DX12ModRefreshRuntimeStateAfterReload();
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	commands.list->SetGraphicsRootSignature(root);
	ID3D12DescriptorHeap *heaps[]{heap.Get()};
	commands.list->SetDescriptorHeaps(1, heaps);
	commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
	const auto snapshot = SnapshotCommandExecutionRuntimeShared();
	std::vector<DX12ResolvedGraphicsSrvBinding> resolved;
	const auto bind = [&](ID3D12Resource *resource, D3D12_SHADER_RESOURCE_VIEW_DESC view) {
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		wrapped->CreateShaderResourceView(resource, &view, heap->GetCPUDescriptorHandleForHeapStart());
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
	const auto texture = [&](D3D12_RESOURCE_DIMENSION type, UINT width, UINT height, UINT16 slices, UINT16 mips) {
		D3D12_HEAP_PROPERTIES properties{};
		properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = type;
		desc.Width = width;
		desc.Height = height;
		desc.DepthOrArraySize = slices;
		desc.MipLevels = mips;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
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
	DX12SetTextureMatchResolution(static_cast<UINT>(previousResolution >> 32), static_cast<UINT>(previousResolution));
	Check(commands.list->Close());
}

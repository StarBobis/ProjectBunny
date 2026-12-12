void TestNamedTextureCopies(ID3D12Device *device)
{
	const auto ini = std::filesystem::current_path() / (L"texture-copies-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	std::ofstream(ini) << "[ResourceBound]\nmatch_format=R16_UINT\n[ResourceMsaa]\n[ResourceResolved]\n[ResourceSaved]\n[ResourceObserved]\n[ResourceEmpty]\n[ResourceScratch]\n"
		"[ResourceBufferSource]\ntype=Buffer\nformat=R32_UINT\ndata=01000000\n"
		"[ResourceBufferEmpty]\ntype=Buffer\nformat=R32_UINT\nbyte_width=0\n"
		"[CommandListBind]\nResourceBound=ref ps-t0\n[CommandListResolve]\nResourceResolved=resolve_msaa ResourceBound\n"
		"[CommandListResolveSlot]\nResourceResolved=resolve_msaa ps-t0\n"
		"[CommandListResolveCopy]\nResourceMsaa=copy ResourceBound\nResourceResolved=resolve_msaa ResourceMsaa\n"
		"[CommandListSave]\nResourceSaved=copy ResourceResolved\n[CommandListObserve]\nResourceObserved=copy ResourceSaved\n"
		"[CommandListOptional]\nResourceScratch=ref ResourceSaved\nResourceScratch=copy ResourceEmpty unless_null\n"
		"ResourceScratch=ref ResourceEmpty unless_null\nResourceScratch=resolve_msaa ResourceEmpty unless_null\n"
		"ResourceScratch=copy ResourceMissing unless_null\nResourceScratch=ref ResourceMissing unless_null\n"
		"ResourceScratch=resolve_msaa ResourceMissing unless_null\n"
		"[CommandListRetainTexture]\nResourceScratch=ref ResourceSaved\nResourceScratch=copy ResourceBufferEmpty unless_null\n"
		"ResourceScratch=ref ResourceBufferEmpty unless_null\nResourceScratch=copy ResourceMissing\n"
		"[CommandListMissingReference]\nResourceScratch=ref ResourceMissing\n"
		"[CommandListRetainAlias]\nResourceScratch=ref ResourceSaved\nResourceScratch=ref ResourceBufferSource\n"
		"ResourceScratch=copy ResourceMissing\nResourceScratch=copy ResourceBufferEmpty unless_null\n"
		"ResourceScratch=ref ResourceBufferEmpty unless_null\nResourceScratch=ref ResourceScratch\n"
		"[CommandListEmptyBufferCopy]\nResourceScratch=copy ResourceBufferEmpty\n"
		"[CommandListEmptyBufferRef]\nResourceScratch=ref ResourceBufferEmpty\n"
		"[CommandListEmptyBufferDefault]\nResourceScratch=ResourceBufferEmpty\n"
		"[CommandListCopyEmpty]\nResourceScratch=ref ResourceSaved\nResourceScratch=copy ResourceEmpty\n"
		"[CommandListRefEmpty]\nResourceScratch=ref ResourceSaved\nResourceScratch=ref ResourceEmpty\n"
		"[CommandListResolveEmpty]\nResourceScratch=ref ResourceSaved\nResourceScratch=resolve_msaa ResourceEmpty\n"
		"[CommandListCopyNull]\nResourceScratch=ref ResourceSaved\nResourceScratch=copy null unless_null\n"
		"[CommandListRefNull]\nResourceScratch=ref ResourceSaved\nResourceScratch=ref null unless_null\n"
		"[CommandListResolveNull]\nResourceScratch=ref ResourceSaved\nResourceScratch=resolve_msaa null unless_null\n"
		"[CommandListSingleSample]\nResourceResolved=resolve_msaa ResourceSaved\n";
	Require(DX12ModRuntimeLoad(ini.c_str()), "load named texture transfers");
	DX12ModRefreshRuntimeStateAfterReload();
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap named texture device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {1, &range};
	parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	const D3D12_DESCRIPTOR_HEAP_DESC srvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> srv, rtv;
	Check(wrapped->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srv)));
	Check(wrapped->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtv)));
	const auto run = [&](List &commands, const wchar_t *name) {
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		DX12ModIaReplacement replacement;
		RunNamedCommandList(device, native, name, &replacement, nullptr);
	};
	constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
	const auto current = [](const wchar_t *name) {
		const auto found = gLoadedResources.find(name);
		Require(found != gLoadedResources.end(), "find the named texture snapshot");
		const auto &view = found->second.primaryTextureView;
		Require(view && view->resource, "the named snapshot has a live texture view");
		return view->resource.Get();
	};
	std::set<ID3D12Resource *> snapshots;
	UINT nextDescriptor = 0;
	const auto record = [&](List &commands, UINT width, UINT red, bool copyMsaa) {
		D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
		D3D12_RESOURCE_DESC image{};
		image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		image.Width = width;
		image.Height = 2;
		image.DepthOrArraySize = 2;
		image.MipLevels = 1;
		image.SampleDesc.Count = 4;
		image.Format = copyMsaa ? format : DXGI_FORMAT_R8G8B8A8_TYPELESS;
		image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ComPtr<ID3D12Resource> input;
		Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&input)));
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = format;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
		view.Texture2DMSArray = {1, 1}; // Resolve also needs the slice outside this SRV.
		const auto offset = nextDescriptor++ * device->GetDescriptorHandleIncrementSize(srvDesc.Type);
		const D3D12_CPU_DESCRIPTOR_HANDLE cpu{srv->GetCPUDescriptorHandleForHeapStart().ptr + offset};
		const D3D12_GPU_DESCRIPTOR_HANDLE gpu{srv->GetGPUDescriptorHandleForHeapStart().ptr + offset};
		wrapped->CreateShaderResourceView(input.Get(), &view, cpu);
		ID3D12DescriptorHeap *heaps[]{srv.Get()};
		commands.list->SetDescriptorHeaps(1, heaps);
		commands.list->SetGraphicsRootSignature(root.Get());
		commands.list->SetGraphicsRootDescriptorTable(0, gpu);
		run(commands, L"CommandListBind");
		Require(DX12CpuResourceMatchFormat(nullptr, L"ResourceBound", {}, migoto::ResourceProperty::MatchFormat) == -1.f,
			"successful pipeline capture clears the prior matching format");
		for (UINT slice = 0; slice < 2; ++slice) {
			D3D12_RENDER_TARGET_VIEW_DESC target{};
			target.Format = format;
			target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
			target.Texture2DMSArray = {slice, 1};
			auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
			wrapped->CreateRenderTargetView(input.Get(), &target, handle);
			const float color[]{float(red + slice) / 255, 0, 0, 1};
			commands.list->ClearRenderTargetView(handle, color, 0, nullptr);
		}
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {input.Get(), 1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
		commands.list->ResourceBarrier(1, &barrier);
		const auto prior = gLoadedResources.find(L"ResourceResolved");
		auto *previous = prior != gLoadedResources.end() ? prior->second.drawSrvTextureResource : nullptr;
		run(commands, L"CommandListResolve");
		const auto unchanged = gLoadedResources.find(L"ResourceResolved");
		Require((unchanged == gLoadedResources.end() ? nullptr : unchanged->second.drawSrvTextureResource) == previous,
			"an unknown slice outside the SRV keeps the previous destination");
		barrier.Transition.Subresource = 0;
		commands.list->ResourceBarrier(1, &barrier);
		run(commands, copyMsaa ? L"CommandListResolveCopy" : L"CommandListResolveSlot");
		auto *resolved = current(L"ResourceResolved");
		const auto desc = resolved->GetDesc();
		Require(resolved != previous && desc.Width == width && desc.DepthOrArraySize == 2 && desc.SampleDesc.Count == 1 &&
			desc.Format == format, "resolve to an independent full-array single-sample texture");
		run(commands, L"CommandListSave");
		auto *saved = current(L"ResourceSaved");
		snapshots.emplace(saved);
		run(commands, L"CommandListSingleSample");
		Require(current(L"ResourceResolved") == resolved, "an unsupported single-sample resolve preserves the destination");
		run(commands, L"CommandListOptional");
		Require(current(L"ResourceScratch") == current(L"ResourceSaved"), "optional empty and missing sources retain the previous texture");
		const auto cleared = [] {
			return !gLoadedResources.at(L"ResourceScratch").primaryTextureView && gResourceAliases.Resolve(L"ResourceScratch") == L"null";
		};
		for (const auto *clear : {L"CommandListEmptyBufferCopy", L"CommandListEmptyBufferDefault", L"CommandListEmptyBufferRef"}) {
			run(commands, L"CommandListRetainTexture");
			Require(gResourceAliases.Resolve(L"ResourceScratch") == L"ResourceScratch" && current(L"ResourceScratch") == saved,
				"optional empty buffers and an undeclared copy preserve a pinned texture");
			run(commands, clear);
			Require(cleared() && current(L"ResourceSaved") == saved,
				"a declared empty buffer clears the pinned texture without an intervening buffer alias");
			run(commands, L"CommandListRetainAlias");
			Require(gResourceAliases.Resolve(L"ResourceScratch") == L"ResourceBufferSource",
				"an undeclared copy, optional empty sources and self-reference preserve the buffer alias");
			run(commands, clear);
			Require(cleared() && current(L"ResourceSaved") == saved,
				"a declared empty buffer clears its alias and any previous texture under the same name");
		}
		run(commands, L"CommandListRetainTexture");
		run(commands, L"CommandListMissingReference");
		Require(gResourceAliases.Resolve(L"ResourceScratch") == L"ResourceScratch" && current(L"ResourceScratch") == saved,
			"an undeclared reference preserves the pinned texture");
		run(commands, L"CommandListRetainAlias");
		run(commands, L"CommandListMissingReference");
		Require(gResourceAliases.Resolve(L"ResourceScratch") == L"ResourceBufferSource",
			"an undeclared reference preserves the buffer alias");
		for (const auto *clear : {L"CommandListCopyEmpty", L"CommandListRefEmpty", L"CommandListResolveEmpty"}) {
			run(commands, clear);
			Require(cleared(), "a runtime empty texture clears without unless_null");
		}
		for (const auto *clear : {L"CommandListCopyNull", L"CommandListRefNull", L"CommandListResolveNull"}) {
			run(commands, clear);
			Require(cleared(), "an explicit null clears even with unless_null");
		}
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		commands.list->ResourceBarrier(1, &barrier);
		Check(commands.list->Close());
	};

	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 1024);
	const auto observe = [&](List &commands) {
		run(commands, L"CommandListObserve"); // Captures the current named result in this recording.
		auto *observed = current(L"ResourceObserved");
		for (UINT slice = 0; slice < 2; ++slice) {
			D3D12_TEXTURE_COPY_LOCATION dest{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
			dest.PlacedFootprint = {slice * 512ull, {format, 1, 1, 1, 256}};
			D3D12_TEXTURE_COPY_LOCATION src{observed, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
			src.SubresourceIndex = slice;
			const D3D12_BOX pixel{0, 0, 0, 1, 1, 1};
			commands.list->CopyTextureRegion(&dest, 0, 0, 0, &src, &pixel);
		}
		Check(commands.list->Close());
	};
	const auto replay = [&](List &commands, UINT red) {
		commands.Submit(queue.Get());
		Drain(device, queue.Get());
		UINT *pixels = nullptr;
		Check(readback->Map(0, nullptr, reinterpret_cast<void **>(&pixels)));
		const std::array<UINT, 2> actual{pixels[0], pixels[512 / sizeof(UINT)]};
		const D3D12_RANGE noWrite{};
		readback->Unmap(0, &noWrite);
		const std::array<UINT, 2> expected{0xff000000 | red, 0xff000000 | (red + 1)};
		if (actual != expected)
			fprintf(stderr, "Replay pixels: %08x/%08x expected %08x/%08x\n", actual[0], actual[1], expected[0], expected[1]);
		Require(actual == expected, "read both original slices on replay");
	};
	List first(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), second(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT),
		third(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), resized(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	List oldReader(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), newReader(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(first, 4, 17, false);
	auto *firstAllocation = current(L"ResourceSaved"); // The writer's allocator retains it for replay.
	observe(oldReader);
	ComPtr<ID3D12Fence> gate, firstDone;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&firstDone)));
	Check(queue->Wait(gate.Get(), 1));
	first.Submit(queue.Get());
	try {
		Check(queue->Signal(firstDone.Get(), 1));
		record(second, 4, 41, true);
		Require(firstDone->GetCompletedValue() == 0, "record the second snapshot while the first submission is in flight");
	} catch (...) {
		if (SUCCEEDED(gate->Signal(1)))
			Drain(device, queue.Get());
		throw;
	}
	Check(gate->Signal(1));
	Drain(device, queue.Get());
	replay(oldReader, 17);
	second.Submit(queue.Get());
	Drain(device, queue.Get());
	record(third, 4, 83, false); // Both the first writer and its reader have completed once.
	auto *sameSizeAllocation = current(L"ResourceSaved");
	third.Submit(queue.Get());
	Drain(device, queue.Get());
	record(resized, 8, 129, true);
	observe(newReader);
	resized.Submit(queue.Get());
	Drain(device, queue.Get());
	std::ofstream(ini) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "retire named copies before replay");
	DX12ModRefreshRuntimeStateAfterReload();
	Require(!gLoadedResources.contains(L"ResourceSaved") && gResourceAliases.Resolve(L"ResourceScratch") == L"ResourceScratch",
		"reload discards the pinned texture and the explicit null binding");
	for (LONG i = 0; i <= RetiredLoadedResourcePresentDelay; ++i)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	replay(oldReader, 17);
	replay(newReader, 129);
	first.Submit(queue.Get());
	replay(newReader, 129);
	replay(oldReader, 17);

	// Model returning the first allocation to a pool solely because its previous
	// submission has completed. The old reader remains executable on that allocation.
	List overwrite(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {firstAllocation, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, DX12ModTextureReadState, D3D12_RESOURCE_STATE_COPY_DEST};
	overwrite.list->ResourceBarrier(1, &barrier);
	overwrite.list->CopyResource(firstAllocation, sameSizeAllocation);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	overwrite.list->ResourceBarrier(1, &barrier);
	Check(overwrite.list->Close());
	overwrite.Submit(queue.Get());
	replay(oldReader, 83); // This reader originally selected 17/18, before the simulated pool overwrite.
	std::filesystem::remove(ini);
	printf("Named full-copy assignments=%u distinct destinations=%zu; replay reds=17/18 and 129/130; simulated reuse=83/84\n",
		nextDescriptor, snapshots.size());
}

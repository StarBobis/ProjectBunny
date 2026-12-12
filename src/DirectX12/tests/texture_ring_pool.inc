void TestTextureRingPool(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &path,
	const std::filesystem::path &shader, ID3D12RootSignature *root, ID3D12PipelineState *pipeline)
{
	const auto firstFile = path.parent_path() / (path.stem().wstring() + L"-pool-template.dds");
	const auto redFile = path.parent_path() / (path.stem().wstring() + L"-pool-red.dds");
	constexpr UINT green = 0xff00ff00, red = 0xff0000ff, blue = 0xffff0000;
	WriteSinglePixelDds(redFile, red);
	const auto load = [&](UINT templatePixel) {
		WriteSinglePixelDds(firstFile, templatePixel);
		std::ofstream ini(path);
		ini << "[PoolPaint]\npool_size=2\npool_index_type=ring\npool_lazy_initialization=1\npool_keep_alive_frames=-1\n"
			"pool_spatial_radius=4\npool_future_option=7\nmax_copies_per_frame=0\nfilename=" << firstFile.filename().string() << "\ncolor_space=linear\n"
			"[PoolZero]\npool_size=0\n[PoolNegative]\npool_size=-2\n"
			"[PoolFixed]\npool_index_type=StAtIc\npool_size=" << (templatePixel == green ? 2 : 3)
			<< "\nfilename=" << firstFile.filename().string() << "\ncolor_space=linear\n"
			"[PoolReadClaims]\npool_index_type=fifo\npool_size=2\npool_allocate_slot_on_missing=1\n"
			"filename=" << firstFile.filename().string() << "\ncolor_space=linear\n"
			"[PoolUnknownMode]\npool_index_type=typo\nfilename=" << firstFile.filename().string() << "\ncolor_space=linear\n"
			"[ResourceRed]\nfilename=" << redFile.filename().string() << "\ncolor_space=linear\n"
			"[ResourceSelected]\n[ResourcePaintSource]\n[ResourcePoolOutput]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n"
			"[CommandListPaint]\nlocal $i=-1.9\nResourcePaintSource=ref ResourceRed\n"
			"PoolPaint[$i]=unless_null ResourcePaintSource ref\nResourcePaintSource=null\nPoolPaint[inf]=null\n"
			"[CommandListOdd]\nlocal $i=1\nResourceSelected=PoolPaint[$i + 2] ref\n"
			"[CommandListEven]\nResourceSelected=ref PoolPaint[-2]\n"
			"[CommandListClear]\nPoolPaint[5]=null unless_null\n"
			"[CommandListKeep]\nResourceSelected=ref ResourceRed\nResourceSelected=ref PoolPaint[-1] unless_null\n"
			"[CommandListAbsent]\nResourceSelected=ref ResourceRed\nResourceSelected=ref PoolZero[0]\nResourceSelected=ref PoolNegative[0]\n"
			"[CommandListNonfinite]\nResourceSelected=ref ResourceRed\nResourceSelected=ref PoolPaint[inf]\n"
			"[CommandListDefault]\nResourceSelected=ref PoolUnknownMode[3]\n"
			"[CommandListFixedPaint]\nPoolFixed[+1e0]=ref ResourceRed\n"
			"[CommandListFixedLast]\nResourceSelected=ref PoolFixed[-1.9]\n"
			"[CommandListFixedOther]\nResourceSelected=ref PoolFixed[2]\n"
			"[CommandListFixedClear]\nPoolFixed[3]=null\n"
			"[CommandListFixedInvalid]\nlocal $i=0\nResourceSelected=ref ResourceRed\n"
			"ResourceSelected=ref PoolFixed[$i]\nResourceSelected=ref PoolFixed[1+1]\n"
			"ResourceSelected=ref PoolFixed[nan]\nResourceSelected=ref PoolFixed[1e999]\nResourceSelected=ref PoolFixed[*]\n"
			"[CommandListFixedSideEffect]\nPoolReadClaims[10]=ref ResourceRed\nPoolReadClaims[11]=null\n"
			"PoolFixed[0+0]=ref PoolReadClaims[20]\nResourceSelected=ref PoolReadClaims[10]\n"
			"[CustomShaderSamplePaint]\ncs=" << shader.filename().string()
			<< "\ncs-t1=ResourceSelected\ncs-u0=ResourcePoolOutput\ndispatch=1,1,1\n";
		ini << migoto::tests::TexturePoolRangeIni(firstFile.filename().string(), redFile.filename().string());
		for (const auto &sample : migoto::tests::poolRangeSamples)
			ini << "[CommandListSelect" << sample.resource << "]\nResourceSelected=ref " << sample.resource << "\n";
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load texture ring pool");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	constexpr size_t rangeStart = 17;
	std::array<UINT, rangeStart + std::size(migoto::tests::poolRangeSamples)> pixels{};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(pixels));
	const auto run = [&](List &list, const wchar_t *name) {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		RunNamedCommandList(device, list.list.Get(), name, &result, &pending);
	};
	const auto sample = [&](List &list, const wchar_t *selector, UINT index) {
		run(list, selector);
		run(list, L"CustomShaderSamplePaint");
		const auto output = EnsureLoadedResourceForPreSkin(device, L"ResourcePoolOutput");
		Require(output && output->uavResource, "sample a pool selection into a GPU output");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output->uavResource, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list.list->ResourceBarrier(1, &barrier);
		list.list->CopyBufferRegion(readback.Get(), index * sizeof(UINT), output->uavResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list.list->ResourceBarrier(1, &barrier);
	};
	List old(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), later(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List fresh(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto setup = [&](List &list) {
		list.list->SetPipelineState(pipeline);
		list.list->SetComputeRootSignature(root);
	};
	load(green);
	setup(old);
	run(old, L"CommandListPaint");
	sample(old, L"CommandListOdd", 0);
	sample(old, L"CommandListEven", 1);
	run(old, L"CommandListFixedPaint");
	sample(old, L"CommandListFixedLast", 10);
	sample(old, L"CommandListFixedOther", 11);
	run(old, L"CommandListRanges");
	for (UINT i = 0; i < std::size(migoto::tests::poolRangeSamples); ++i) {
		const std::string name = std::string("CommandListSelect") + migoto::tests::poolRangeSamples[i].resource;
		sample(old, std::wstring(name.begin(), name.end()).c_str(), static_cast<UINT>(rangeStart) + i);
	}
	Check(old.list->Close());
	setup(later);
	sample(later, L"CommandListOdd", 2);
	run(later, L"CommandListClear");
	sample(later, L"CommandListOdd", 3);
	sample(later, L"CommandListEven", 4);
	sample(later, L"CommandListKeep", 6);
	sample(later, L"CommandListAbsent", 7);
	sample(later, L"CommandListNonfinite", 8);
	sample(later, L"CommandListDefault", 9);
	sample(later, L"CommandListFixedLast", 12);
	run(later, L"CommandListFixedClear");
	sample(later, L"CommandListFixedLast", 13);
	sample(later, L"CommandListFixedInvalid", 14);
	sample(later, L"CommandListFixedSideEffect", 15);
	Check(later.list->Close());
	load(blue);
	setup(fresh);
	sample(fresh, L"CommandListOdd", 5);
	run(fresh, L"CommandListFixedPaint");
	sample(fresh, L"CommandListFixedLast", 16);
	Check(fresh.list->Close());
	std::filesystem::remove(firstFile);
	std::filesystem::remove(redFile);
	std::ofstream(path) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(path.c_str()), "retire texture pool before GPU submission");
	DX12ModRefreshRuntimeStateAfterReload();
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	old.Submit(queue.Get());
	later.Submit(queue.Get());
	fresh.Submit(queue.Get());
	Drain(device, queue.Get());
	void *mapped = nullptr;
	const D3D12_RANGE range{0, sizeof(pixels)}, noWrite{};
	Check(readback->Map(0, &range, &mapped));
	memcpy(pixels.data(), mapped, sizeof(pixels));
	readback->Unmap(0, &noWrite);
	const std::array<UINT, 17> expected{red, green, red, 0, green, blue, red, red, 0, green,
		red, green, red, 0, red, red, blue};
	if (!std::equal(expected.begin(), expected.end(), pixels.begin()))
		for (UINT pixel : pixels)
			fprintf(stderr, "pool pixel %08x\n", pixel);
	Require(std::equal(expected.begin(), expected.end(), pixels.begin()),
		"ring expressions and static literals, rejected indices without FIFO allocation, cross-recording state and F10");
	for (size_t i = 0; i < std::size(migoto::tests::poolRangeSamples); ++i) {
		const auto &sample = migoto::tests::poolRangeSamples[i];
		if (pixels[rangeStart + i] != sample.pixel)
			fprintf(stderr, "%s range RGBA %08x expected %08x\n", sample.resource, pixels[rangeStart + i], sample.pixel);
		Require(pixels[rangeStart + i] == sample.pixel, sample.resource);
	}
}

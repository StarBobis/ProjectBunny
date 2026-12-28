void TestGpuStaticIndexPages(ID3D12Device *device)
{
	const auto root = CreateAuditFixtureDirectory(L"index-pages-", "create static index fixture");
	const auto path = root / L"main.ini";
	const std::string narrow(4096, 'A'), wide(8192, 'B');
	std::ofstream(root / L"a.ib", std::ios::binary) << narrow;
	std::ofstream(root / L"b.IB", std::ios::binary) << wide;
	const auto load = [&](bool pair) {
		std::ofstream ini(path);
		ini << "[ResourceA]\ntype=Buffer\nformat=R16_UINT\nfilename=a.ib\n"
			"[ResourceRW]\ntype=RWBuffer\nformat=R16_UINT\nfilename=a.ib\n"
			"[ResourceFloat]\ntype=Buffer\nformat=R32_FLOAT\nfilename=a.ib\n";
		if (pair)
			ini << "[ResourceB]\ntype=Buffer\nformat=R32_UINT\nfilename=b.IB\n"
				"[ResourcePad]\ntype=Buffer\nformat=R16_UINT\nfilename=a.ib\nbyte_width=4100\n";
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"publish static index fixture");
	};
	D3D12_FEATURE_DATA_D3D12_OPTIONS16 options{};
	const bool supported = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16,
		&options, sizeof(options))) && options.GPUUploadHeapSupported;
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	load(true);
	ComPtr<ID3D12Resource> a, b;
	std::weak_ptr<void> page;
	{
		const auto first = EnsureLoadedResourceForPreSkin(device, L"ResourceA");
		const auto second = EnsureLoadedResourceForPreSkin(device, L"ResourceB");
		Require(first && second && first->format == DXGI_FORMAT_R16_UINT && second->format == DXGI_FORMAT_R32_UINT &&
			first->byteWidth == narrow.size() && second->byteWidth == wide.size(), "independent index views");
		Require(first->staticIndexPage == second->staticIndexPage && bool(first->staticIndexPage) == supported,
			"share on GPU_UPLOAD devices only");
		page = first->staticIndexPage;
		a = first->resource;
		b = second->resource;
		for (auto *name : {L"ResourcePad", L"ResourceRW", L"ResourceFloat"}) {
			const auto other = EnsureLoadedResourceForPreSkin(device, name);
			Require(other && !other->staticIndexPage, "keep padded, writable and non-index uploads unchanged");
		}
		load(false);
		const auto single = EnsureLoadedResourceForPreSkin(device, L"ResourceA");
		Require(single && !single->staticIndexPage, "one candidate does not open a heap");
	}
	for (LONG i = 0; i <= RetiredLoadedResourcePresentDelay; ++i)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	Require(page.expired(), "retire the page owner while retaining the native buffers");
	const auto expected = narrow + wide;
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, expected.size());
	List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	copy.list->CopyBufferRegion(readback.Get(), 0, a.Get(), 0, narrow.size());
	copy.list->CopyBufferRegion(readback.Get(), narrow.size(), b.Get(), 0, wide.size());
	Check(copy.list->Close());
	DX12UploadChannelWaitOnQueue(queue.Get());
	copy.Submit(queue.Get());
	Drain(device, queue.Get());
	const D3D12_RANGE range{0, expected.size()}, noWrite{};
	void *mapped = nullptr;
	Check(readback->Map(0, &range, &mapped));
	const bool matches = !memcmp(mapped, expected.data(), expected.size());
	readback->Unmap(0, &noWrite);
	Require(matches, "retained buffers keep disjoint contents after reload");
	std::filesystem::remove_all(root);
	printf("PASS static indices after reload (%s)\n", supported ? "shared GPU_UPLOAD page" : "committed fallback");
}

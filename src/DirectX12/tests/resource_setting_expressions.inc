void TestResourceSettingExpressions(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &path)
{
	const auto child = path.parent_path() / (path.stem().wstring() + L"-sizes.ini");
	const auto dds = path.parent_path() / (path.stem().wstring() + L"-sizes.dds");
	WriteSinglePixelDds(dds, 0xff00ff00);
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const auto ia = EmptyIaHashState();
	DX12ModIaReplacement result;
	DX12CommandListExecutor executor(device, native, ia, {}, &result);
	auto &vm = executor.mVm;
	const auto replaySeed = [] { SeedExpressionRandom(73u - 0x9e3779b9u * GetExpressionRandomSampleCount(), 41u); };
	replaySeed();
	std::array<int, 9> expected{};
	for (auto &value : expected)
		value = static_cast<int>(RandomExpressionValue(1024));
	for (const bool reload : {false, true}) {
		const int base = reload ? 9 : 4;
		const int offset = reload ? 13 : 6;
		std::ofstream(child) << "namespace=Sizes\n[Constants]\nglobal $base=" << base <<
			"\n$base=101\n[ResourceLocal]\narray=-5\nmips=0b10+1\nheight=$base+$offset\nwidth=$BASE*2.5\nwidth=999\n";
		{
			std::ofstream root(path);
			root << "[Include]\ninclude=" << child.filename().string() <<
				"\n[Constants]\nglobal $base=30\nglobal $offset=" << offset <<
				"\nglobal $decl_sample=random(1024)\nglobal $run_sample=0\n";
			if (!reload)
				root << "global $removed=23\n";
			root << "$offset=80\n$run_sample=random(1024)\n"
				"[ResourceZ]\nmips=random(1024)\nmax_copies_per_frame=1+random(1024)\n"
				"[ResourcePhysical]\nfilename=" << dds.filename().string() <<
				"\nwidth=$removed\nheight=random(1)+frame_time\narray=random(1)+$missing\nmips=-1\n"
				"[ResourceA]\narray=random(1024)\nmips=random(1024)\nheight=random(1024)\nwidth=random(1024)\n"
				"max_copies_per_frame=1+random(1024)\n";
		}
		replaySeed();
		const auto before = GetExpressionRandomSampleCount();
		bool warnings = false;
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, &warnings, nullptr,
			reload ? DX12ModLoadReason::UserReload : DX12ModLoadReason::Initial) && warnings,
			"invalid resource sizes warn and allow the current configuration to load");
		DX12ModRefreshRuntimeStateAfterReload();
		Require(GetExpressionRandomSampleCount() == before + expected.size() &&
			static_cast<int>(vm.Evaluate(L"$decl_sample")) == expected[0] &&
			static_cast<int>(vm.Evaluate(L"$run_sample")) == expected[8],
			"Constants declarations and commands each sample once, on either side of resource settings");
		const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
		const auto checkLimit = [&](const wchar_t *name, int maximum) {
			auto *limit = Bunny::FindCommandFrameLimit(snapshot->frameLimits.get(), name);
			Require(limit != nullptr, "publish the evaluated resource copy limit");
			for (int i = 0; i < maximum; ++i)
				Require(limit->Enter(), "admit each copy up to the evaluated limit");
			Require(!limit->Enter(), "stop at the resource's own random sample");
		};
		checkLimit(L"resourcea", expected[1] + 1);
		Require(vm.Evaluate(L"ResourceA->width") == expected[2] && vm.Evaluate(L"ResourceA->height") == expected[3] &&
			vm.Evaluate(L"ResourceA->mips") == expected[4] && vm.Evaluate(L"ResourceA->array") == expected[5],
			"resource sizes sample in DX11 field order, irrespective of INI key order");
		checkLimit(L"resourcez", expected[6] + 1);
		Require(vm.Evaluate(L"ResourceZ->mips") == expected[7], "resource sections sample in case-insensitive name order");
		Require(vm.Evaluate(L"ResourceLocal->width", L"Sizes") == static_cast<int>(base * 2.5) &&
			vm.Evaluate(L"ResourceLocal->height", L"Sizes") == base + offset &&
			vm.Evaluate(L"ResourceLocal->mips", L"Sizes") == 3 && vm.Evaluate(L"ResourceLocal->array", L"Sizes") == -5,
			"properties use the first local key, declaration values, root fallback and signed integer conversion");
		Require(vm.Evaluate(L"ResourcePhysical->width") == (reload ? 1 : 23) &&
			vm.Evaluate(L"ResourcePhysical->height") == 1 && vm.Evaluate(L"ResourcePhysical->array") == 1 &&
			vm.Evaluate(L"ResourcePhysical->mips") == 1,
			"invalid, removed and -1 size settings fall back to the loaded DDS description");
	}
	std::filesystem::remove(child);
	std::filesystem::remove(dds);
	std::filesystem::remove(path);
}

void TestPresentTextureRingPool(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain,
	const std::filesystem::path &dir)
{
	using Input = RecordedControllers;
	constexpr UINT green = 0xff00ff00, red = 0xff0000ff, blue = 0xffff0000;
	const auto config = dir / L"pool-phases.ini";
	const auto source = dir / L"pool-source.dds";
	const auto defaults = dir / L"pool-default.dds";
	WriteSinglePixelDds(defaults, green);
	WriteSinglePixelDds(source, red);
	std::ofstream(dir / L"pool-vs.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position"
		"{return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / L"pool-ps.hlsl") << "Texture2D<float4> tex:register(t3);"
		"float4 main(float4 p:SV_Position):SV_Target{return tex.Load(int3(0,0,0));}";
	const auto load = [&](const char *commands, DX12ModLoadReason reason) {
		std::ofstream ini(config);
		ini << "[Constants]\nglobal $presses=0\nglobal $releases=0\nglobal $paint=1\n" << commands
			<< "[ResourceSelected]\nfilename=pool-default.dds\ncolor_space=linear\n"
			"[ResourcePaint]\nfilename=pool-source.dds\ncolor_space=linear\nmatch_format=R16_UINT\n"
			"[PoolPaint]\npool_size=2\nfilename=pool-default.dds\ncolor_space=linear\nmatch_format=R32_UINT\n"
			"[CustomShaderShow]\nvs=pool-vs.hlsl\nps=pool-ps.hlsl\ncull=none\no0=set_viewport bb\n"
			"ps-t3=ResourceSelected\ndraw=3,0\n";
		ini.close();
		Require(DX12ModRuntimeLoad(config.c_str(), nullptr, nullptr, nullptr, reason, Input::Read),
			"load Key and independent Present pool references");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	const auto pixels = [&](UINT expected, const char *description) {
		const auto values = ReadPresentPixels(device, queue, chain);
		if (values != std::array{expected, expected})
			fprintf(stderr, "%s: %08x %08x expected %08x\n", description, values[0], values[1], expected);
		Require(values == std::array{expected, expected}, description);
	};
	constexpr auto key = "[KeyPaint]\nkey=XB2_A\ntype=hold\nrun=CommandListChoose\n[CommandListChoose]\n"
		"$presses=$presses+1\nlocal $i=-1.9\nPoolPaint[$i]=unless_null ResourcePaint ref\n"
		"PoolPaint[inf]=null\nResourceSelected=ref PoolPaint[$i+5]\n"
		"post $releases=$releases+1\npost local $j=3\npost PoolPaint[$j]=null unless_null\n"
		"post ResourceSelected=ref PoolPaint[1]\n[Present]\npost run=CustomShaderShow\n";
	Input::hardware = {};
	auto &port = Input::hardware.slots[1];
	port.connected = true;
	load(key, DX12ModLoadReason::Initial);
	const auto present = [&] { Check(chain->Present(0, 0)); };
	present();
	pixels(green, "before key press the named texture contains the file default");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	present();
	present();
	pixels(red, "a physical key press loads the previously unused file using its local Ring index");
	MigotoCommandVmUtils::State vm;
	Require(vm.Evaluate(L"$presses") == 1 && vm.Evaluate(L"$releases") == 0, "a held trigger executes the pool write once");
	port.state.Gamepad.wButtons = 0;
	present();
	present();
	pixels(0, "key release clears the slot and publishes its null view");
	Require(vm.Evaluate(L"$presses") == 1 && vm.Evaluate(L"$releases") == 1, "the release runs the post phase once");
	// ServicePresent runs inside the wrapper with the native swap chain.
	ComPtr<IDXGISwapChain> activeChain;
	Check(DX12Wrapper::Unwrap(chain)->QueryInterface(IID_PPV_ARGS(&activeChain)));
	const auto inject = [&](const char *phase) {
		const auto reply = DX12Mcp::ModKey(L"KeyPaint", 0, phase, activeChain.Get());
		Require(reply.find("\"active\"") != std::string::npos, "dispatch a registered MCP hold");
	};
	inject("press");
	inject("press");
	present();
	pixels(red, "the physical poll preserves an injected press and its texture");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	present();
	inject("release");
	present();
	pixels(red, "releasing remote input while physical input is held retains the texture");
	port.state.Gamepad.wButtons = 0;
	present();
	pixels(0, "the final physical release publishes null");
	Require(vm.Evaluate(L"$presses") == 2 && vm.Evaluate(L"$releases") == 2,
		"overlapping physical and repeated remote input deliver one pair of edges");

	inject("press");
	load(key, DX12ModLoadReason::UserReload);
	present();
	pixels(green, "F10 retires the injected hold and the captured slot together");
	Require(vm.Evaluate(L"$presses") == 0 && vm.Evaluate(L"$releases") == 0,
		"the first post-reload poll leaves the new hold untouched");
	load("[KeyPaint]\nkey=Q\ntype=hold\ndelay=8\nrelease_delay=6\nrun=CommandListDelayed\n"
		"[CommandListDelayed]\n$presses=$presses+1\npost $releases=$releases+1\n", DX12ModLoadReason::UserReload);
	const auto sample = [&](UINT tick, bool down) {
		Bunny::MigotoKeyBindingUtils::ProcessBindings(gKeyBindings, gKeyFrame,
			[down](int vk) { return down && vk == 'Q'; }, {},
			[&](const std::wstring &list, bool post) { DX12CommandListExecutor::RunKeyCommandPhase(list, post, 0, activeChain.Get()); },
			[tick] { return tick; });
	};
	sample(100, true);
	inject("press");
	sample(107, true);
	Require(vm.Evaluate(L"$presses") == 0, "overlap with a pending physical press preserves its delay");
	sample(108, true);
	inject("release");
	sample(109, false);
	sample(114, false);
	Require(vm.Evaluate(L"$presses") == 1 && vm.Evaluate(L"$releases") == 0,
		"physical release remains pending until its own deadline");
	sample(115, false);
	Require(vm.Evaluate(L"$releases") == 1, "physical release matures once after remote release");

	constexpr auto phase = "[Present]\nrun=CommandListStage\npost run=CommandListShow\n[CommandListStage]\n"
		"local $i=3\nif $paint\nPoolPaint[$i]=ref ResourcePaint\n$paint=0\nendif\n"
		"ResourceSelected=ref PoolPaint[$i]\nResourceSelected=ref PoolPaint[inf] unless_null\n"
		"[CommandListShow]\npost local $slot=-1\npost PoolPaint[$slot]=null\npost run=CustomShaderShow\n";
	load(phase, DX12ModLoadReason::UserReload);
	present();
	// F10 retires the configuration after the old Present has recorded its back buffer.
	// Read its pixels after retirement, before another frame can overwrite the buffer.
	WriteSinglePixelDds(source, blue);
	load(phase, DX12ModLoadReason::UserReload);
	pixels(red, "a submitted Present retains its selected view across F10");
	present();
	pixels(blue, "new Present pre and post phases see the reloaded texture and preserve their captured view");
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "pool expressions execute directly at Present");
	present();
	pixels(0, "the next pre phase observes the preceding post clear");
	load("[PoolFixed]\npool_size=2\npool_index_type=static\nfilename=pool-default.dds\ncolor_space=linear\n"
		"[KeyFixed]\nkey=XB2_A\ntype=hold\nrun=CommandListFixedKey\n"
		"[CommandListFixedKey]\nPoolFixed[+1e0]=ref ResourcePaint\nPoolFixed[$paint]=null\n"
		"post PoolFixed[*]=null unless_null\n[Present]\nResourceSelected=ref PoolFixed[-1.9]\n"
		"ResourceSelected=ref PoolFixed[0+0]\npost run=CustomShaderShow\n", DX12ModLoadReason::UserReload);
	present();
	pixels(green, "standalone Present reads a static slot's file template");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	present();
	present();
	pixels(blue, "the Key and Present programs share the fixed slot and reject expression indices");
	port.state.Gamepad.wButtons = 0;
	present();
	present();
	pixels(0, "the Key post phase clears the assigned static slots drawn by Present");
	load("[Present]\nif $paint\nPoolPaint[1]=ref ResourcePaint\n$paint=0\nendif\n"
		"ResourceSelected=ref PoolPaint[1]\nPoolPaint[*]=null\npost run=CustomShaderShow\n", DX12ModLoadReason::UserReload);
	present();
	pixels(blue, "a Present retains the selected Ring texture across its own whole-range clear");
	present();
	pixels(0, "the following Present observes the cleared Ring slot");
	load("[PoolKeyRange]\npool_size=2\npool_index_type=static\nfilename=pool-default.dds\n"
		"[KeyRanges]\nkey=XB2_A\ntype=hold\nrun=CommandListRangeKey\n"
		"[CommandListRangeKey]\nPoolPaint[*]=ref ResourcePaint\npost PoolPaint[*]=null\n"
		"[Present]\nPoolKeyRange[0:1]=ref PoolPaint[-1:0]\nResourceSelected=ref PoolKeyRange[1]\n"
		"post run=CustomShaderShow\n", DX12ModLoadReason::UserReload);
	present();
	pixels(green, "independent Present copies a wrapped physical template range");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	present();
	present();
	pixels(blue, "a Key broadcasts a file view to the range read by Present");
	port.state.Gamepad.wButtons = 0;
	present();
	present();
	pixels(0, "Present observes the range after the Key release clears its source");
	load("[Constants]\nglobal $original=-9\n$original=ResourcePaint->originalformat\n"
		"[KeyMeta]\nkey=XB2_A\ntype=hold\nrun=CommandListMeta\n"
		"[CommandListMeta]\nif ResourcePaint->getmatchformat == DXGI_FORMAT_R16_UINT\nPoolPaint[*]=ref ResourcePaint\nendif\n"
		"[PoolMeta]\npool_size=2\n[Present]\nPoolMeta[0:1]=ref PoolPaint[-1:0]\nResourceSelected=ref PoolMeta[1]\n"
		"post if ResourceSelected->originalformat == DXGI_FORMAT_R16_UINT || ResourceSelected->getmatchformat == DXGI_FORMAT_R32_UINT\n"
		"post run=CustomShaderShow\npost endif\n", DX12ModLoadReason::UserReload);
	Require(vm.Evaluate(L"$original") == static_cast<float>(DXGI_FORMAT_R16_UINT), "Constants reads metadata from the incoming declaration");
	present();
	pixels(green, "Present reads the file template's matching format after a physical range reference");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	present();
	present();
	pixels(blue, "Key and Present select the broadcast allocation and its matching format");
	port.state.Gamepad.wButtons = 0;
	present();
	std::ofstream(dir / L"capacity-scope.ini") << migoto::tests::poolSizeNamespace;
	for (unsigned size : {3u, 9u}) {
		const auto commands = migoto::tests::PoolCapacityIni(size) +
			"[Include]\ninclude=capacity-scope.ini\n";
		load(commands.c_str(), DX12ModLoadReason::UserReload);
		Require(vm.Evaluate(L"$capacity") == size && vm.Evaluate(L"$fixed") == 5 &&
			vm.Evaluate(L"$fifo") == 4 && vm.Evaluate(L"$guard") == 37,
			"Constants reads the incoming generation's empty pools and rejects missing pool assignments");
		present();
		Require(vm.Evaluate(L"$scoped") == 7 && vm.Evaluate(L"$fallback") == 5 &&
			vm.Evaluate(L"$qualified") == 9, "Present and nested commands resolve local, global and qualified pool names");
		port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
		present();
		Require(vm.Evaluate(L"$fromkey") == 4, "a Key command reads the pool after its invalid Key condition was discarded");
		port.state.Gamepad.wButtons = 0;
		present();
	}
	load("$presses=28\n$presses=#PoolPaint[0]\n$presses=PoolPaint[0]->Size\n$presses=PoolPaint->Width\n"
		"$presses=#PoolQueue\n$presses=#PoolSpatial\n$presses=#PoolBuffer\n"
		"$releases=#PoolSetting\n[PoolSpatial]\npool_index_type=spatial\n[PoolBuffer]\ntype=buffer\n"
		"[PoolSetting]\npool_size=#PoolPaint\n", DX12ModLoadReason::UserReload);
	Require(vm.Evaluate(L"$presses") == 28 && vm.Evaluate(L"$releases") == 1,
		"retired, unsupported and indexed pools leave the assignment intact and static settings use their default");
	load("[PoolOne]\npool_index_type=fifo\npool_size=1\npool_allocate_slot_on_missing=1\nfilename=pool-default.dds\n"
		"[Present]\nPoolOne[47]=ref ResourcePaint\n$presses=#PoolOne\nResourceSelected=ref PoolOne[47]\n"
		"post run=CustomShaderShow\n", DX12ModLoadReason::UserReload);
	present();
	Require(vm.Evaluate(L"$presses") == 1, "allocated FIFO retains its configured capacity");
	pixels(blue, "reading the capacity of a full single-slot FIFO preserves its owner and texture");
	Input::hardware = {};
	for (const auto *name : {L"pool-vs.hlsl", L"pool-ps.hlsl", L"pool-source.dds", L"pool-default.dds", L"pool-phases.ini", L"capacity-scope.ini"})
		std::filesystem::remove(dir / name);
}

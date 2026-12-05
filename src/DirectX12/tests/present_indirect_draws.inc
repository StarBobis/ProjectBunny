// Uses the indexed Present fixture's shaders and five-entry R32 index buffer.
template<class Load>
void TestPresentIndirectDraws(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain,
	const std::filesystem::path &dir, const Load &load)
{
	const auto path = dir / L"draw-arguments.buf";
	const std::array<UINT, 16> arguments{
		0, 3, 1, 0, 0, 3, 2, 2, UINT(-3), 4, 4, 1, 2, 0, 0, 0};
	const auto write = [&](const auto &data) {
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char *>(data.data()), sizeof(data));
		Require(out.good(), "write indirect draw arguments at offsets 4, 20 and 40");
	};
	const std::string ini =
		"global $offset=4\n[Present]\nResourceArgAlias=ref ResourceArgs\nib=ResourceIndices\npost run=CustomShaderDrawArgs\n"
		"[CustomShaderDrawArgs]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ncull=none\n"
		"x2=2\ny2=0\nz2=0\nw2=0\ndraw=3,0\n"
		"x2=0\ny2=1\ndrawinstancedindirect=ResourceArgAlias,$offset\n"
		"x2=1\ny2=2\nz2=1\nw2=1\ndrawindexedinstancedindirect=ResourceArgAlias,4*5\nResourceArgAlias=null\n"
		// Each invalid draw would cover both halves in white if executed.
		"x2=2\ny2=4\nz2=0\nw2=0\ndrawinstancedindirect=ResourceArgAlias,4\n"
		"drawinstancedindirect=ResourceArgs,2\ndrawinstancedindirect=ResourceArgs,52\n"
		"drawinstancedindirect=ResourceArgs,-$offset\ndrawinstancedindirect=ResourceMissing,0\n"
		"drawinstancedindirect=vb0,4\ndrawinstancedindirect=ResourceArgs,4,0\n"
		"drawinstancedindirect=ResourceWritable,4\ndrawinstancedindirect=ResourceScoped,0\ndrawinstancedindirect=ResourcePromoted,4\n"
		"drawindexedinstancedindirect=ResourceArgs,40\nib=null\ndrawindexedinstancedindirect=ResourceArgs,20\n"
		"[ResourceArgs]\ntype=Buffer\nformat=R32_UINT\nfilename=draw-arguments.buf\n"
		"[ResourceWritable]\ntype=RWBuffer\nformat=R32_UINT\nfilename=draw-arguments.buf\n"
		"[ResourcePromoted]\ntype=Buffer\nformat=R32_UINT\nfilename=draw-arguments.buf\n"
		"[ResourceScoped]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\n"
		"[ResourceIndices]\nformat=R32_UINT\nfilename=wide.ib\n";
	write(arguments);
	load(ini);
	// A plain Buffer can later acquire a UAV; its immutable seed would paint white.
	{
		List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto promoted = EnsureLoadedResourceForPreSkin(device, L"ResourcePromoted");
		Require(promoted && EnsureResourceUavLocked(device, recording.list.Get(), promoted.Get(), sizeof(UINT), 0, true),
			"promote a file-backed argument buffer to a writable resource");
		Check(recording.list->Close());
	}
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "indirect overlay runs independently of the game draw");
	Check(chain->Present(0, 0));
	const std::array<UINT, 2> colors{0xff0000ff, 0xff00ff00};
	const auto checkPixels = [&](const std::array<UINT, 2> &expected, const char *label) {
		const auto actual = ReadPresentPixels(device, queue, chain);
		if (actual != expected)
			fprintf(stderr, "%s: got %08x %08x, expected %08x %08x\n", label, actual[0], actual[1], expected[0], expected[1]);
		Require(actual == expected, label);
	};
	checkPixels(colors,
		"indirect vertex and indexed draws produce red and green halves with invalid operations following them");

	// Submit the same arguments again but hold the queue. F10 and the new
	// on-disk file must not alter the already recorded native command.
	ComPtr<IDXGISwapChain3> native;
	Check(DX12Wrapper::Unwrap(chain)->QueryInterface(IID_PPV_ARGS(&native)));
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(queue->Wait(gate.Get(), 1));
	try {
		DX12PresentCall call;
		DX12ModRunPresentPhase(native.Get(), call, false);
		Require(DX12ModRunPresentPhase(native.Get(), call, true), "submit indirect arguments behind a fence");
		auto zeroWork = arguments;
		zeroWork[2] = zeroWork[6] = 0; // InstanceCount in the two valid records.
		write(zeroWork);
		Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, (dir / L"main.ini").c_str()),
			"reload the original INI through the F10 entry while the GPU queue is blocked");
		DX12HotPathState::Update();
		for (LONG i = 0; i <= RetiredLoadedResourcePresentDelay; ++i)
			DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
		DX12ModRetirePresentResources();
	} catch (...) {
		gate->Signal(1);
		Drain(device, queue);
		throw;
	}
	Check(gate->Signal(1));
	checkPixels(colors, "queued draws keep their previous argument allocation after F10");
	DXGI_PRESENT_PARAMETERS parameters{};
	Check(chain->Present1(0, 0, &parameters));
	checkPixels({0xff000000, 0xff000000},
		"reloaded zero-instance arguments leave the direct black background intact");
	load("[Present]\npost run=CustomShaderMalformed\n"
		"[CustomShaderMalformed]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ndrawinstancedindirect=vb0,0\n");
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "an invalid explicit draw must not become an implicit quad");
	DX12PresentCall malformed;
	DX12ModRunPresentPhase(native.Get(), malformed, false);
	Require(!DX12ModRunPresentPhase(native.Get(), malformed, true), "malformed source produces no overlay work");

	load("global $host=0\n[Present]\n$host=$host+1\nrun=CustomShaderHostIndirect\n"
		"[CustomShaderHostIndirect]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ndraw=3,0\ndrawindexedinstancedindirect=ResourceArgs,20\n"
		"[ResourceArgs]\ntype=Buffer\nfilename=draw-arguments.buf\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "a missing standalone index binding requires the caller path");
	List host(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	DX12ModIaReplacement replacement{};
	DX12ModPreparePresentReplacement(host.list.Get(), &replacement);
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$host") == 1 && replacement.customElementRecords.empty(),
		"the caller retains its graphics state with an unsupported indirect element, even after an explicit draw");
	Check(host.list->Close());
	std::filesystem::remove(path);
}

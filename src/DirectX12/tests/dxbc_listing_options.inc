std::vector<uint8_t> MakeDxbcListingFixture()
{
	constexpr char source[] = "cbuffer Params : register(b0) { uint unused; uint probeValue; };"
		"RWByteAddressBuffer result : register(u0); [numthreads(1,1,1)] void main(){result.Store(0,probeValue);}";
	ComPtr<ID3DBlob> compiled;
	Check(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &compiled, nullptr));
	auto *data = static_cast<const uint8_t *>(compiled->GetBufferPointer());
	std::vector<uint8_t> original(data, data + compiled->GetBufferSize()), listing;
	Require(DX12DisassembleDxbc(original, listing, {}), "disassemble FXC shader with reflection");
	std::string text(listing.begin(), listing.end());
	const auto ret = text.find("\nret");
	Require(ret != text.npos, "locate the final return");
	// A four-word D3D10_SB_CUSTOMDATA_OPAQUE instruction. Retain the original
	// RDEF so this same shader exercises both user options independently.
	text.insert(ret, "\nundecipherable custom data 00001035 00000004 11223344 55667788");
	std::vector<char> assembly(text.begin(), text.end());
	std::vector<AssemblerParseError> errors;
	auto bytes = AssembleFluganWithOptionalSignatureParsing(&assembly, false, original.data(), original.size(), &errors);
	Require(!bytes.empty() && errors.empty(), "assemble the opaque instruction with original RDEF");
	return bytes;
}

void TestDxbcListingOptions(ID3D12Device *device)
{
	const auto dir = CreateAuditFixtureDirectory(L"dxbc-listing-", "create DXBC options fixture");
	const auto ini = dir / L"d3dx.ini", fixes = dir / L"fixes", cache = dir / L"cache";
	unsigned configuration = 0;
	const auto configure = [&](const char *options, std::optional<bool> expectedWarnings = {}) {
		++configuration;
		std::ofstream(ini) << "[Rendering]\ncache_shaders=1\ncache_directory=" << cache.string()
			<< "\noverride_directory=" << fixes.string() << "\n" << options <<
			"[Constants]\nglobal $offset=0\nglobal $index=0\nglobal $opaque=0\n"
			"[ShaderRegexOffset]\nshader_model=cs_5_0\n$offset=$offset+1\n[ShaderRegexOffset.Pattern]\n"
			"probeValue;[^\\n]*Offset:\\s*4\\b\n"
			"[ShaderRegexIndex]\nshader_model=cs_5_0\n$index=$index+1\n[ShaderRegexIndex.Pattern]\n"
			"probeValue;[^\\n]*Index:\\s*0\\.y\\b\n"
			"[ShaderRegexOpaque]\nshader_model=cs_5_0\n$opaque=$opaque+1\n[ShaderRegexOpaque.Pattern]\n"
			"^undecipherable custom data 00001035 00000004 11223344 55667788$\n";
		if (!expectedWarnings.has_value()) {
			DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
			return;
		}
		bool warnings = false;
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, &warnings, nullptr, DX12ModLoadReason::UserReload) &&
			warnings == *expectedWarnings, "typed rendering option reports missing, duplicate and invalid values");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	configure("");
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap DXBC listing device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	const auto bytecode = MakeDxbcListingFixture();
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[0].Constants = {0, 0, 2};
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{2, params};
	ComPtr<ID3DBlob> serialized;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {bytecode.data(), bytecode.size()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	DX12PsoShaderInfo info;
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()), &info),
		"wrapped game shader has a recorded hash");
	wchar_t stem[32];
	swprintf_s(stem, L"%016llx-cs", info.cs);
	const auto dat = cache / (std::wstring(stem) + L"_dx12_regex.dat");
	const auto asmFile = fixes / (std::wstring(stem) + L".asm.txt");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 4);
	auto bufferDesc = readback->GetDesc();
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	ComPtr<ID3D12Resource> output;
	Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	UINT value = 37;
	const auto dispatch = [&](bool indexed, bool opaque) {
		List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
		recording.list->SetComputeRootSignature(root.Get());
		const UINT constants[]{0, ++value};
		recording.list->SetComputeRoot32BitConstants(0, 2, constants, 0);
		recording.list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
		recording.list->SetPipelineState(pipeline.Get());
		recording.list->Dispatch(1, 1, 1);
		MigotoCommandVmUtils::State vm;
		const auto offsetMatches = vm.Evaluate(L"$offset"), indexMatches = vm.Evaluate(L"$index"),
			opaqueMatches = vm.Evaluate(L"$opaque");
		if (offsetMatches != int(!indexed) || indexMatches != int(indexed) || opaqueMatches != int(opaque)) {
			std::fprintf(stderr, "DXBC config %u, offset/index/opaque expected %d/%d/%d, got %g/%g/%g\n",
				configuration, !indexed, indexed, opaque, offsetMatches, indexMatches, opaqueMatches);
			Require(false, "game dispatch runs exactly the matching listing groups");
		}
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		recording.list->ResourceBarrier(1, &barrier);
		Check(recording.list->Close());
		ID3D12CommandList *batch[]{DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get())};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		void *mapped = nullptr;
		Check(readback->Map(0, nullptr, &mapped));
		const auto actual = *static_cast<const UINT *>(mapped);
		readback->Unmap(0, nullptr);
		Require(actual == value && std::filesystem::is_regular_file(dat), "original CS writes the expected UAV value and cache exists");
	};
	dispatch(false, false);
	configure("patch_assembly_cb_offsets=true\n");
	dispatch(true, false);
	DX12RequestShaderDump();
	Require(DX12ShaderDumpIsCaptureRequested(), "F9 arms with index display");
	configure("disassemble_undecipherable_custom_data=true\n");
	dispatch(false, true);
	const auto collectDump = [&] {
		DXGIHookRuntime::BeginShaderDumpCapture();
		BindingEvent event{};
		event.shaderInfo = info;
		event.captureSessionId = DX12CaptureLedger::CurrentCaptureSessionId();
		Require(DX12CaptureLedger::RecordEvent(&event) == DX12CaptureLedgerRecordResult::Stored, "record WARP shader for F9");
		Require(DX12ShaderDumpEndCapture(), "finish F9 collection");
		DXGIHookRuntime::FinishShaderDumpCapture();
		const auto deadline = GetTickCount64() + 10000;
		while (DX12ShaderDumpIsBusy() && GetTickCount64() < deadline)
			Sleep(5);
		Require(!DX12ShaderDumpIsBusy(), "F9 writer finishes");
		// F9 also writes a plain .bin. Leaving it in override_directory would
		// select it on the next F10 and suppress this stage's regex commands.
		const auto dumpedBinary = fixes / (std::wstring(stem) + L".bin");
		std::vector<uint8_t> captured;
		Require(ReadFileBytes(dumpedBinary.c_str(), &captured) && captured == bytecode,
			"F9 exports the original game bytecode");
		std::filesystem::rename(dumpedBinary, dir / (L"captured-" + std::to_wstring(configuration) + L".bin"));
		std::ifstream file(asmFile, std::ios::binary);
		std::string listing{std::istreambuf_iterator<char>(file), {}};
		Require(listing.find("undecipherable custom data 00001035 00000004 11223344 55667788") != listing.npos,
			"manual dumps preserve opaque bytes even when ShaderRegex omits them");
		return listing;
	};
	Require(collectDump().find("Index:    0.y") != std::string::npos, "F9 retained its armed layout across reload");
	std::filesystem::rename(asmFile, dir / L"indexed.asm.txt");
	constexpr auto both = "patch_assembly_cb_offsets=1\ndisassemble_undecipherable_custom_data=1\n";
	configure(both);
	dispatch(true, true);
	std::filesystem::last_write_time(dat, std::filesystem::file_time_type::clock::now() - std::chrono::hours(3));
	const auto stamp = std::filesystem::last_write_time(dat);
	configure(both);
	dispatch(true, true);
	Require(std::filesystem::last_write_time(dat) == stamp, "matching options reuse the disk entry");
	configure("patch_assembly_cb_offsets=invalid\ndisassemble_undecipherable_custom_data=0\n");
	dispatch(false, false);
	DX12RequestShaderDump();
	Require(collectDump().find("Offset:    4") != std::string::npos, "F9 uses byte offsets after disabling the option");
	configure("patch_assembly_cb_offsets=true\npatch_assembly_cb_offsets=false\n"
		"disassemble_undecipherable_custom_data=\ndisassemble_undecipherable_custom_data=true\n", true);
	dispatch(true, true);
	configure("patch_assembly_cb_offsets=invalid\npatch_assembly_cb_offsets=true\n"
		"disassemble_undecipherable_custom_data=invalid\ndisassemble_undecipherable_custom_data=true\n", true);
	dispatch(false, false);
	const auto samples = GetExpressionRandomSampleCount();
	configure("patch_assembly_cb_offsets=random(1) + $index\n", true);
	dispatch(false, false);
	Require(GetExpressionRandomSampleCount() == samples, "early option rejects the previous generation variable before sampling");
	std::ofstream(dir / L"child.ini") << "namespace=ListingOverride\n[Rendering]\n"
		"patch_assembly_cb_offsets=true\npatch_assembly_cb_offsets=false\ndisassemble_undecipherable_custom_data=true\n";
	configure("patch_assembly_cb_offsets=true\ndisassemble_undecipherable_custom_data=false\n"
		"[Include]\ninclude=child.ini\n", false);
	dispatch(false, true);
	const auto candidate = cache / (std::wstring(stem) + L"_regex.txt");
	const auto readCandidate = [&] {
		std::ifstream file(candidate, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), {});
	};
	constexpr auto edit = "[ShaderRegexWrite]\nshader_model=cs_5_0\n[ShaderRegexWrite.Pattern]\n^ret$\n"
		"[ShaderRegexWrite.Pattern.Replace]\nnop\\nret\n";
	const auto exportRules = std::string("export_fixed=1\n") + edit;
	// A cache entry created with export disabled remains usable. Only a cold
	// evaluation has candidate source and may publish or remove a listing.
	configure(edit);
	dispatch(false, false);
	Require(!std::filesystem::exists(candidate), "export defaults to off");
	configure(exportRules.c_str());
	dispatch(false, false);
	Require(!std::filesystem::exists(candidate), "enabling export alone leaves a cache hit alone");
	Require(std::filesystem::remove(dat), "force a cold evaluation of the edited shader");
	configure(exportRules.c_str());
	dispatch(false, false);
	const auto generated = readCandidate();
	Require(generated.starts_with("//[ShaderRegexWrite]\n") && generated.find("\nnop\nret") != generated.npos,
		"DXBC candidate names only the editing group and contains its actual instructions");
	const auto lockedRules = std::string("export_fixed=1\npatch_assembly_cb_offsets=1\n") + edit;
	const auto reading = CreateFileW(candidate.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(reading != INVALID_HANDLE_VALUE, "hold the old export open without delete sharing");
	configure(lockedRules.c_str());
	dispatch(true, false);
	CloseHandle(reading);
	Require(readCandidate() == generated, "a reader denying rename leaves the complete old export intact");
	configure("export_fixed=1\n");
	dispatch(false, false);
	Require(!std::filesystem::exists(candidate), "a cold match-only reload removes stale generated text");
	std::ofstream(candidate) << "user-authored assembly";
	configure(exportRules.c_str());
	dispatch(false, false);
	Require(readCandidate() == "user-authored assembly", "a colliding user filename survives a cold patch");
	auto edited = generated;
	edited.replace(edited.find("\nnop\n"), 5, "\nret\n"); // Keep both the generated header and footer, and the same length.
	std::ofstream(candidate, std::ios::binary) << edited;
	configure("export_fixed=1\n");
	dispatch(false, false);
	Require(readCandidate() == edited, "a user edit to a generated listing survives stale cleanup");
	std::ofstream(candidate, std::ios::binary) << generated;
	std::ofstream(ini) << "[Rendering]\nexport_fixed=1\ncache_directory=" << cache.string()
		<< "\n[ShaderRegexModelOnly]\nshader_model=cs_5_0\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	List modelOnly(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
	modelOnly.list->SetPipelineState(pipeline.Get());
	Check(modelOnly.list->Close());
	Require(!std::filesystem::exists(candidate), "a model-only rule without commands cleans up at the next game bind");
	std::filesystem::remove_all(dir);
}

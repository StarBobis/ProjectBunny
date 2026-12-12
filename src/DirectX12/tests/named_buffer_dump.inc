static void TestGpuCommandDumpLifetime(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	ID3D12RootSignature *root, ID3D12PipelineState *pipeline, UINT64 shaderHash)
{
	{
		std::ofstream config(ini);
		config << "[Hunting]\nhunting=1\nanalyse_options=dump_cb\n[ResourceMoment]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\n"
			"[ShaderOverrideMoment]\nhash=" << std::hex << shaderHash <<
			"\nhandling=skip\nclear=ResourceMoment 0x12345678\ndump=buf ResourceMoment\n";
	}
	const auto reload = [&] {
		Require(DX12ModRuntimeLoad(ini.c_str()), "load GPU command dump fixture");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	reload();
	wchar_t dir[MAX_PATH];
	UINT64 captureId = 0;
	const auto begin = [&] {
		Require(DX12UiActions::RunFrameAnalysisRequest() && DX12FrameAnalysisState::GetPath(dir, MAX_PATH, &captureId),
			"arm capture for queued command dumps");
		DX12FrameAnalysis::BeginCapture();
	};
	const auto record = [&](List &commands) {
		commands.list->SetComputeRootSignature(root);
		commands.list->SetPipelineState(pipeline);
		commands.list->Dispatch(1, 1, 1);
		Check(commands.list->Close());
	};
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto submit = [&](List &commands) {
		ID3D12CommandList *lists[] = {commands.list.Get()};
		queue->ExecuteCommandLists(1, lists);
	};
	const auto finish = [&] {
		Require(DX12FrameAnalysis::EndCapture(), "stop accepting GPU dump occurrences");
		DX12FrameAnalysis::FinishCommandReadbacks(dir, captureId);
		DX12FrameAnalysis::End();
	};
	const auto content = [](const std::filesystem::path &path) {
		std::ifstream file(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), {});
	};
	const auto payloads = [&] {
		std::vector<std::string> names;
		const std::array<UINT, 4> expected{0x12345678, 0x12345678, 0x12345678, 0x12345678};
		for (const auto &entry : std::filesystem::directory_iterator(dir)) {
			if (entry.path().extension() == L".buf") {
				Require(content(entry.path()) == std::string(reinterpret_cast<const char *>(expected.data()), sizeof(expected)),
					"publish the GPU bytes copied by this recording");
				names.push_back(entry.path().filename().string().substr(0, 10));
			}
		}
		std::sort(names.begin(), names.end());
		return names;
	};
	begin();
	List discarded(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), late(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List resetAfterSubmit(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), replay(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List savedReplay(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(discarded);
	Check(discarded.list->Reset(discarded.allocator.Get(), nullptr));
	Check(discarded.list->Close());
	record(late);
	record(resetAfterSubmit);
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(queue->Wait(gate.Get(), 1));
	submit(resetAfterSubmit);
	ComPtr<ID3D12CommandAllocator> otherAllocator;
	Check(wrapped->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&otherAllocator)));
	Check(resetAfterSubmit.list->Reset(otherAllocator.Get(), nullptr));
	Check(resetAfterSubmit.list->Close());
	Check(gate->Signal(1));
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	record(replay);
	submit(replay);
	Drain(device, queue.Get());
	// GPU execution is complete. Exercise the second legal submission before servicing the CPU reader.
	submit(replay);
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	record(savedReplay);
	submit(savedReplay);
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	submit(savedReplay);
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	finish();
	const auto log = content(std::filesystem::path(dir) / L"log.jsonl");
	Require(payloads() == std::vector<std::string>{"cmd-000003", "cmd-000005"} &&
		log.find("\"occurrence\":1,\"reason\":\"recording_discarded\"") != std::string::npos &&
		log.find("\"occurrence\":2,\"reason\":\"not_submitted\"") != std::string::npos &&
		log.find("\"occurrence\":4,\"reason\":\"replayed_before_readback\"") != std::string::npos,
		"reset, unsubmitted, replayed and already published recordings retain distinct outcomes");
	std::filesystem::remove_all(dir);
	const UINT64 retiredCapture = captureId;
	begin();
	const UINT marker = 99;
	Require(captureId != retiredCapture && !DX12FrameAnalysis::WriteCommandBuffer(dir, 1, L"stale",
		DX12AnalysisOptions::Binary, &marker, sizeof(marker), sizeof(marker), retiredCapture, DX12ModGetReloadGenerationFast()),
		"even a caller holding the new directory cannot publish a retired occurrence");
	submit(late);
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	List oldGeneration(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(oldGeneration);
	submit(oldGeneration);
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	const UINT64 previousGeneration = DX12ModGetReloadGenerationFast();
	reload();
	Require(!DX12FrameAnalysis::WriteCommandBuffer(dir, 1, L"stale",
		DX12AnalysisOptions::BothFormats, &marker, sizeof(marker), sizeof(marker), captureId, previousGeneration) &&
		!std::filesystem::exists(std::filesystem::path(dir) / L"cmd-000001-stale.txt"),
		"the staged publication checks for an intervening F10");
	// A reload can leave the capture active while retiring its named resource views.
	const auto describe = [&](UINT64 session, UINT64 generation) {
		const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 3, 2, 1, 2,
			DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
		return DX12FrameAnalysis::WriteCommandDescription(dir, 1, L"snapshot", desc, 0, session, generation);
	};
	const auto currentGeneration = DX12ModGetReloadGenerationFast();
	const auto description = std::filesystem::path(dir) / L"cmd-000001-snapshot.dsc";
	Require(!describe(retiredCapture, currentGeneration) && !describe(captureId, previousGeneration) &&
		!std::filesystem::exists(description), "a retired capture or configuration cannot publish a named description");
	Require(describe(captureId, currentGeneration) && content(description).starts_with("type=Texture2D width=3 height=2 "),
		"the current configuration can publish its description in the same capture");
	finish();
	Require(payloads().empty() && content(std::filesystem::path(dir) / L"log.jsonl").find(
		"\"occurrence\":1,\"reason\":\"configuration_reloaded\"") != std::string::npos,
		"a late submission from the previous capture and a pre-F10 result cannot publish into the next capture");
	std::filesystem::remove_all(dir);

	// Keep the pathname fixed while opening two independent capture sessions.
	const auto fixture = CreateAuditFixtureDirectory(L"reused-analysis-", "create a fixed analysis fixture root");
	const auto capturePath = fixture / L"capture";
	const auto beginAtFixture = [&] {
		Require(DX12FrameAnalysisState::BeginAtDirectoryForAudit(capturePath.c_str()),
			"begin frame analysis in the known fixture directory");
		DX12FrameAnalysis::RequestCapture();
		Require(DX12FrameAnalysisState::GetPath(dir, MAX_PATH, &captureId), "read the selected capture path");
		DX12FrameAnalysis::BeginCapture();
	};
	beginAtFixture();
	DX12CaptureLedger::BeginCapture(10);
	const UINT64 oldLedger = DX12CaptureLedger::CurrentCaptureSessionId();
	const UINT64 cancelled = DX12FrameAnalysisState::CapturingSession();
	Require(DX12FrameAnalysis::EndCapture(cancelled) == cancelled, "arm the old Present completion");
	Require(cancelled == captureId, "Present retains the identity of its draining capture");
	DX12FrameAnalysis::End();
	DX12CaptureLedger::EndCapture(oldLedger, cancelled);
	DX12CaptureLedger::Clear(oldLedger);
	std::filesystem::remove_all(capturePath);
	beginAtFixture();
	Require(capturePath == dir && cancelled != captureId, "reopen the same directory in a new capture session");
	DX12CaptureLedger::BeginCapture(11);
	const UINT64 newLedger = DX12CaptureLedger::CurrentCaptureSessionId();
	Require(newLedger != oldLedger && DX12CaptureLedger::WaitForSubmittedFrameWork(oldLedger, cancelled) &&
		!DX12FrameAnalysis::EndCapture(cancelled), "a Present returning from an old drain cannot advance the new frame");
	constexpr unsigned emptyPresents = 8;
	for (unsigned i = 1; i <= emptyPresents; ++i)
		Require(DX12CaptureLedger::WaitForSubmittedFrameWork(newLedger, captureId) == (i < emptyPresents),
			"the new ledger retains its full allowance of empty Presents");
	DXGIHookRuntime::CompleteCaptureOrBeginNext(nullptr, cancelled, false);
	DX12FrameAnalysis::LogCaptureFunc(cancelled, "FrameAnalysisComplete", nullptr);
	DX12FrameAnalysis::End(cancelled);
	Require(DX12FrameAnalysis::IsCapturing() &&
		content(std::filesystem::path(dir) / L"log.jsonl").find("FrameAnalysisComplete") == std::string::npos,
		"the cancelled Present cannot complete or close a new capture in the same directory");
	List delayed(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(delayed);
	Check(queue->Wait(gate.Get(), 2));
	submit(delayed);
	finish();
	Check(gate->Signal(2));
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	Require(payloads().empty() && content(std::filesystem::path(dir) / L"log.jsonl").find(
		"\"occurrence\":1,\"reason\":\"readback_timeout\"") != std::string::npos,
		"a fence that retires after the F8 deadline cannot publish its bytes late");
	DX12CaptureLedger::EndCapture(newLedger, captureId);
	DX12CaptureLedger::Clear(newLedger);
	std::filesystem::remove_all(fixture);
}

void TestNamedBufferDump(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	ID3D12RootSignature *root, ID3D12PipelineState *drawPipeline, UINT64 vsHash,
	ID3D12PipelineState *computePipeline, UINT64 csHash)
{
	const std::string source("\x00\x00\x80\x3f\x00\x00\x00\x40\x00\x00\x40\x40\x00\x00\x80\x40\xab", 17);
	const std::string other("\x00\x00\xa0\x40\x00\x00\xc0\x40\x00\x00\xe0\x40\x00\x00\x00\x41", 16);
	auto input = ini;
	input.replace_extension(L".dump.buf");
	std::ofstream(input, std::ios::binary).write(source.data(), source.size());
	{
		std::ofstream config(ini);
		config << "[Hunting]\nhunting=1\n"
			"[ResourceSource]\ntype=Buffer\nstride=16\nfilename=" << input.filename().string() << "\n"
			"[ResourceOther]\ntype=Buffer\nstride=16\ndata=0000a0400000c0400000e04000000041\n"
			"[ResourceAlias]\n[ResourceEmpty]\n"
			"[ResourceGpu]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\n"
			"[CommandListDraw?After]\ndump=txt ResourceOther\n"
			"[ShaderOverrideDumpDraw]\nhash=" << std::hex << vsHash <<
			"\npre dump=buf ResourceSource\npost run=CommandListDraw?After\n"
			"[ShaderOverrideDumpDispatch]\nhash=" << csHash <<
			"\nResourceAlias=ref ResourceSource\ndump=ResourceAlias\ndump=buf DESC ResourceAlias\n"
			"if 0\ndump=buf ResourceOther\nendif\n"
			"dump=desc ResourceEmpty\ndump=ResourceMissing\ndump=ResourceGpu\n"
			"dump=unsupported ResourceOther\ndump=ps-t0\n"
			"post ResourceAlias=ref ResourceOther\npost dump=desc ResourceAlias\npost dump=BUF ResourceAlias\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load command buffer dump fixture");
	DX12ModRefreshRuntimeStateAfterReload();
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	commands.list->SetGraphicsRootSignature(root);
	commands.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	commands.list->SetComputeRootSignature(root);
	const auto draw = [&] {
		commands.list->SetPipelineState(drawPipeline);
		commands.list->DrawInstanced(3, 1, 0, 0);
	};
	const auto dispatch = [&] {
		commands.list->SetPipelineState(computePipeline);
		commands.list->Dispatch(1, 1, 1);
	};
	dispatch();
	Require(DX12UiActions::RunFrameAnalysisRequest(), "arm command dumps through the F8 action");
	wchar_t capture[MAX_PATH];
	Require(DX12FrameAnalysis::GetPath(capture, MAX_PATH), "F8 created its capture directory");
	const auto files = [&] {
		std::vector<std::filesystem::path> result;
		for (const auto &entry : std::filesystem::directory_iterator(capture))
			if (entry.path().filename().wstring().starts_with(L"cmd-"))
				result.push_back(entry.path());
		std::sort(result.begin(), result.end());
		return result;
	};
	const auto read = [](const std::filesystem::path &path) {
		std::ifstream stream(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(stream), {});
	};
	draw();
	dispatch();
	Require(files().empty(), "armed commands wait for the capture frame");
	DX12FrameAnalysis::BeginCapture();
	draw();
	auto output = files();
	const auto matches = [](const std::filesystem::path &path, const wchar_t *suffix) {
		return Bunny::IniDocumentText::ToLower(path.filename().wstring()).ends_with(suffix);
	};
	Require(output.size() == 2 && matches(output[0], L"[shaderoverridedumpdraw]-resourcesource.buf") &&
		read(output[0]) == source && matches(output[1], L"[commandlistdraw_after]-resourceother.txt") &&
		read(output[1]).find("buf[0].w: 8") != std::string::npos, "wrapped Draw runs the pre and post dump lists in order");
	// A dump observes the GPU resource already loaded for this generation.
	std::ofstream(input, std::ios::binary).write(other.data(), other.size());
	dispatch();
	output = files();
	Require(output.size() == 8 && matches(output[2], L"[shaderoverridedumpdispatch]-resourcealias.buf") &&
		read(output[2]) == source && output[2].stem() == output[3].stem() && output[3].extension() == L".txt" &&
		read(output[3]).find("stride: 16") != std::string::npos && read(output[3]).find("buf[0].w: 4") != std::string::npos &&
		read(output[4]) == source && output[4].stem() == output[5].stem() && output[5].extension() == L".dsc" &&
		read(output[5]).find("type=Buffer byte_width=17 stride=16 ") == 0 &&
		matches(output[6], L"[shaderoverridedumpdispatch]-resourcealias.dsc") &&
		read(output[6]).find("type=Buffer byte_width=16 stride=16 ") == 0 && read(output[7]) == other,
		"default dumps both formats, repeated dumps are distinct, and Dispatch post resolves its current alias");
	const auto occurrence = std::stoull(output.back().filename().wstring().substr(4, 6));
	wchar_t nextPrefix[40];
	swprintf_s(nextPrefix, L"cmd-%06llu-", occurrence + 1);
	const auto collision = std::filesystem::path(capture) / (nextPrefix + output.front().filename().wstring().substr(11));
	std::ofstream(collision) << "existing";
	draw();
	draw();
	output = files();
	Require(output.size() == 12 && read(collision) == "existing" && read(output[10]) == source &&
		matches(output[11], L"[commandlistdraw_after]-resourceother.txt"),
		"a failed publish preserves the existing file, cleans its temporary file, and allows later dumps");
	Require(DX12FrameAnalysis::EndCapture(), "finish the command dump capture");
	dispatch();
	DX12FrameAnalysis::End();
	draw();
	Require(files() == output, "draining and inactive sessions emit no command files");
	Check(commands.list->Close());
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	commands.Submit(queue.Get());
	Drain(device, queue.Get());
	std::filesystem::remove(input);
	std::filesystem::remove_all(capture);
	TestGpuCommandDumpLifetime(device, wrapped, ini, root, computePipeline, csHash);
}

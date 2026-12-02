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
}

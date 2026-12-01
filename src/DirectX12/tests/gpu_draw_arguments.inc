void TestGpuDrawArguments(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *object = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &object), "wrap the graphics argument device");
	wrapped.Attach(static_cast<ID3D12Device *>(object));
	const auto dir = std::filesystem::current_path() / (L"gpu-draw-args-" + std::to_wstring(GetCurrentProcessId()));
	std::filesystem::create_directories(dir);
	const auto ini = dir / L"main.ini";
	const auto compile = [](const std::string &code, const char *profile) {
		ComPtr<ID3DBlob> shader, errors;
		Check(D3DCompile(code.data(), code.size(), nullptr, nullptr, nullptr, "main", profile, 0, 0, &shader, &errors));
		return shader;
	};
	const auto writeProducer = [&](const wchar_t *file, UINT vertices, UINT start) {
		const auto blob = compile("RWBuffer<uint> args:register(u0); [numthreads(1,1,1)] void main(){"
			"args[1]=" + std::to_string(vertices) + ";args[2]=1;args[3]=" + std::to_string(start) + ";args[4]=0;}", "cs_5_0");
		std::ofstream stream(dir / file, std::ios::binary);
		stream.write(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
		Require(stream.good(), "write GPU argument producer");
	};
	writeProducer(L"left.cso", 3, 0);
	writeProducer(L"right.cso", 3, 3);
	writeProducer(L"zero.cso", 0, 0);
	const auto vs = compile("struct V{float4 p:SV_Position;nointerpolation uint side:COLOR;};"
		"V main(uint id:POSITION){V v;uint c=id%3;v.p=float4(c==1?3:-1,c==2?3:-1,0,1);v.side=id/3;return v;}", "vs_5_0");
	const auto ps = compile("float4 main(float4 p:SV_Position,nointerpolation uint side:COLOR):SV_Target{"
		"if((p.x>=1)!=(side!=0))discard;return side?float4(0,1,0,1):float4(1,0,0,1);}", "ps_5_0");
	ComPtr<ID3D12RootSignature> root;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> encoded;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr));
	Check(wrapped->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &pipeline);
	const D3D12_INPUT_ELEMENT_DESC idElement{"POSITION", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
	pipeline.InputLayout = {&idElement, 1};
	pipeline.pRootSignature = root.Get();
	pipeline.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	pipeline.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	ComPtr<ID3D12PipelineState> pso;
	Check(wrapped->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pso)));
	DX12PsoShaderInfo info{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &info) && info.hasPS,
		"register the game pixel shader");
	{
		std::ofstream config(ini);
		config << "[Constants]\nglobal $mode=0\n[ShaderOverrideDrawArgs]\nhash=" << std::hex << info.ps <<
			"\nhandling=skip\nrun=CommandListGpuDraw\n[CommandListGpuDraw]\nResourceAlias=ref ResourceWork\n"
			"if $mode==1\nrun=CustomShaderLeft\nelif $mode==2\ndrawinstancedindirect=ResourceAlias,4\nelse\n"
			"drawinstancedindirect=ResourceWork,4\nrun=CustomShaderLeft\ndrawinstancedindirect=ResourceAlias,4\n"
			"run=CustomShaderRight\ndrawinstancedindirect=ResourceAlias,8/2\n"
			"drawinstancedindirect=ResourceAlias,2\ndrawinstancedindirect=ResourceAlias,20\ndrawinstancedindirect=ResourceMissing,0\n"
			"run=CustomShaderZero\nrun=CustomShaderConditional\ndrawinstancedindirect=ResourceAlias,4\nendif\n"
			"[ResourceWork]\ntype=RWBuffer\nformat=R32_UINT\narray=5\ncompute_scope=recording\n"
			"[ResourceNoGroups]\ntype=Buffer\nformat=R32_UINT\ndata=000000000100000001000000\n"
			"[CustomShaderLeft]\ncs=left.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderRight]\ncs=right.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderZero]\ncs=zero.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderConditional]\ncs=left.cso\ncs-u0=ResourceWork\ndispatchindirect=ResourceNoGroups,0\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial), "load argument producers and draw override");
	DX12HotPathState::Update();

	const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 2; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count = 1; desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> target;
	Check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	const std::array<UINT, 6> vertexIDs{0, 1, 2, 3, 4, 5};
	auto vertices = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	void *data = nullptr;
	const D3D12_RANGE noRead{};
	Check(vertices->Map(0, &noRead, &data));
	memcpy(data, vertexIDs.data(), sizeof(vertexIDs));
	vertices->Unmap(0, nullptr);
	const D3D12_VERTEX_BUFFER_VIEW vb{vertices->GetGPUVirtualAddress(), sizeof(vertexIDs), sizeof(UINT)};
	auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 512);
	auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto record = [&](List &recording, UINT mode, size_t expectedDraws) {
		auto *list = recording.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		const D3D12_VIEWPORT viewport{0,0,2,1,0,1};
		const D3D12_RECT scissor{0,0,2,1};
		const float black[]{0,0,0,1};
		list->SetPipelineState(pso.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetComputeRootSignature(root.Get());
		list->IASetVertexBuffers(0, 1, &vb);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		list->ClearRenderTargetView(rtv, black, 0, nullptr);
		MigotoCommandVmUtils::SetGlobal(L"$mode", mode);
		const auto game = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 0, 0);
		auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
		DX12ModIaReplacement overrideDraw;
		bool dynamic = false;
		Require(runtime && DX12ModPrepareShaderOverrideReplacement(native, runtime->pipelineState, true, {}, game.Parameters(),
			{}, &overrideDraw, dynamic, false, device) && overrideDraw.skip, "prepare the actual game shader override");
		if (overrideDraw.draws.size() != expectedDraws)
			fprintf(stderr, "graphics argument mode %u prepared %zu draws, expected %zu\n", mode, overrideDraw.draws.size(), expectedDraws);
		Require(overrideDraw.draws.size() == expectedDraws, "only preceding unconditional writes in this invocation can supply a draw");
		const DX12IaReplacementExecutorCallbacks callbacks{};
		Require(DX12IaReplacementExecutor::ApplyAndExecute(native, game, {}, &overrideDraw, *runtime, callbacks),
			"execute indirect graphics replacement");
		D3D12_RESOURCE_BARRIER barrier{};
		for (size_t i = 0; i < overrideDraw.draws.size(); ++i) {
			const auto &args = *overrideDraw.draws[i].indirect;
			barrier.Transition = {args.arguments.Get(), 0, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
			native->ResourceBarrier(1, &barrier);
			native->CopyBufferRegion(readback.Get(), 256 + 16 * i, args.arguments.Get(), args.offset, sizeof(D3D12_DRAW_ARGUMENTS));
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			native->ResourceBarrier(1, &barrier);
		}
		barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &barrier);
		D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		dst.PlacedFootprint.Footprint = {desc.Format, 2, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
		native->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
		Check(list->Close());
	};
	const auto submit = [&](List &recording, std::array<UINT, 2> expected) {
		ID3D12CommandList *lists[]{recording.list.Get()};
		queue->ExecuteCommandLists(1, lists);
		Drain(device, queue.Get());
		void *mapped = nullptr;
		D3D12_RANGE read{0, 288}, noWrite{};
		Check(readback->Map(0, &read, &mapped));
		std::array<UINT, 2> pixels{};
		memcpy(pixels.data(), mapped, sizeof(pixels));
		if (expected[0] == 0xff0000ff) {
			std::array<UINT, 8> arguments{};
			memcpy(arguments.data(), static_cast<const BYTE *>(mapped) + 256, sizeof(arguments));
			const std::array<UINT, 8> wanted{3, 1, 0, 0, expected[1] == 0xff00ff00 ? 3u : 0u, 1, 3, 0};
			if (arguments != wanted) {
				fprintf(stderr, "GPU argument words: %u %u %u %u / %u %u %u %u\n", arguments[0], arguments[1],
					arguments[2], arguments[3], arguments[4], arguments[5], arguments[6], arguments[7]);
				readback->Unmap(0, &noWrite);
				Require(false, "both GPU-produced windows preserve their original values");
			}
		}
		readback->Unmap(0, &noWrite);
		if (pixels != expected)
			fprintf(stderr, "GPU draw returned %08x %08x, expected %08x %08x\n", pixels[0], pixels[1], expected[0], expected[1]);
		Require(pixels == expected, "GPU-written per-draw parameters select the correct pixels");
	};
	List pending(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), consumer(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(pending, 1, 0);
	record(consumer, 2, 0);
	submit(consumer, {0xff000000, 0xff000000});
	List old(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(old, 0, 2);
	submit(old, {0xff0000ff, 0xff00ff00});
	writeProducer(L"right.cso", 0, 3);
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "F10 reload replaces the second GPU producer");
	DX12HotPathState::Update();
	List fresh(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(fresh, 0, 2);
	submit(fresh, {0xff0000ff, 0xff000000});
	submit(old, {0xff0000ff, 0xff00ff00});
	for (const auto *file : {L"left.cso", L"right.cso", L"zero.cso", L"main.ini"})
		std::filesystem::remove(dir / file);
	std::filesystem::remove(dir);
}

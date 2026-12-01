void TestGpuDrawArguments(ID3D12Device *device, bool indexed = false)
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
	using Words = std::array<UINT, 5>;
	const Words left{3, 1, indexed ? 1u : 0u, indexed ? UINT(-6) : 0u, 0};
	const Words right{3, 1, indexed ? 4u : 3u, indexed ? UINT(-6) : 0u, indexed ? 7u : 0u};
	const Words invalid{3, 1, 5, UINT(-6), 0}, overflow{4, 1, UINT_MAX - 1, 0, 0};
	auto zeroRight = right;
	zeroRight[indexed ? 1 : 0] = 0;
	const auto writeProducer = [&](const wchar_t *file, const Words &arguments) {
		std::string code = "RWBuffer<uint> args:register(u0);[numthreads(1,1,1)]void main(){";
		for (UINT i = 0; i < (indexed ? 5u : 4u); ++i)
			code += "args[" + std::to_string(i + 1) + "]=" + std::to_string(arguments[i]) + "u;";
		const auto blob = compile(code + "}", "cs_5_0");
		std::ofstream stream(dir / file, std::ios::binary);
		stream.write(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
		Require(stream.good(), "write GPU argument producer");
	};
	writeProducer(L"left.cso", left);
	writeProducer(L"right.cso", right);
	writeProducer(L"zero.cso", zeroRight);
	if (indexed) {
		writeProducer(L"invalid.cso", invalid);
		writeProducer(L"overflow.cso", overflow);
	}
	const auto vs = compile("struct V{float4 p:SV_Position;nointerpolation uint side:COLOR;};"
		"V main(uint id:POSITION){V v;uint c=id%3;v.p=float4(c==1?3:-1,c==2?3:-1,0,1);v.side=id/3;return v;}", "vs_5_0");
	const auto ps = compile("Buffer<uint> witness:register(t1);cbuffer Token:register(b4){uint token;};float4 main(float4 p:SV_Position,nointerpolation uint side:COLOR):SV_Target{"
		"if(token!=123 || witness.Load(5)!=5 || (p.x>=1)!=(side!=0))discard;return side?float4(0,1,0,1):float4(1,0,0,1);}", "ps_5_0");
	ComPtr<ID3D12RootSignature> root;
	D3D12_DESCRIPTOR_RANGE witnessRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
	D3D12_ROOT_PARAMETER parameters[3]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[0].Constants = {4, 0, 1};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	parameters[1].Descriptor = {2, 0};
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[2].DescriptorTable = {1, &witnessRange};
	D3D12_ROOT_SIGNATURE_DESC rootDesc{3, parameters};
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
		const auto draw = indexed ? "drawindexedinstancedindirect=" : "drawinstancedindirect=";
		config << "[Constants]\nglobal $mode=0\n[ShaderOverrideDrawArgs]\nhash=" << std::hex << info.ps <<
			"\nhandling=skip\nrun=CommandListGpuDraw\n[CommandListGpuDraw]\nResourceAlias=ref ResourceWork\n"
			"if $mode==5\nrun=CommandListNarrow\nendif\nif $mode==1\nrun=CustomShaderLeft\nelif $mode==2\n" << draw << "ResourceAlias,4\nelse\n" <<
			draw << "ResourceWork,4\nrun=CustomShaderLeft\n" << draw << "ResourceAlias,4\nrun=CustomShaderRight\n" << draw << "ResourceAlias,8/2\n" <<
			draw << "ResourceAlias,2\n" << draw << "ResourceAlias,20\n" << draw << "ResourceMissing,0\nrun=CustomShaderZero\n";
		if (indexed)
			config << draw << "ResourceAlias,4\nrun=CustomShaderInvalid\n" << draw << "ResourceAlias,4\nrun=CustomShaderOverflow\n" << draw << "ResourceAlias,4\n";
		config << "run=CustomShaderConditional\n" << draw << "ResourceAlias,4\nendif\n"
			"[ResourceWork]\ntype=RWBuffer\nformat=R32_UINT\narray=" << (indexed ? 6 : 5) << "\ncompute_scope=recording\n"
			"[ResourceNoGroups]\ntype=Buffer\nformat=R32_UINT\ndata=000000000100000001000000\n"
			"[CustomShaderLeft]\ncs=left.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderRight]\ncs=right.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderZero]\ncs=zero.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
			"[CustomShaderConditional]\ncs=left.cso\ncs-u0=ResourceWork\ndispatchindirect=ResourceNoGroups,0\n";
		if (indexed)
			config << "[CustomShaderInvalid]\ncs=invalid.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n"
				"[CustomShaderOverflow]\ncs=overflow.cso\ncs-u0=ResourceWork\ndispatch=1,1,1\n";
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
	// After the mod draws, issue a game CS without rebinding either compute root parameter.
	const auto proof = compile("RWByteAddressBuffer result:register(u2);cbuffer Token:register(b4){uint token;};"
		"[numthreads(1,1,1)]void main(){result.Store(0,token);}", "cs_5_0");
	D3D12_COMPUTE_PIPELINE_STATE_DESC proofDesc{};
	proofDesc.pRootSignature = root.Get();
	proofDesc.CS = {proof->GetBufferPointer(), proof->GetBufferSize()};
	ComPtr<ID3D12PipelineState> proofPipeline;
	Check(wrapped->CreateComputePipelineState(&proofDesc, IID_PPV_ARGS(&proofPipeline)));
	D3D12_RESOURCE_DESC word{};
	word.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	word.Width = 256; word.Height = 1; word.DepthOrArraySize = 1; word.MipLevels = 1; word.SampleDesc.Count = 1;
	word.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; word.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> proofOutput;
	Check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &word, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		nullptr, IID_PPV_ARGS(&proofOutput)));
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
	const D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	Check(wrapped->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)));
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Buffer.NumElements = static_cast<UINT>(vertexIDs.size());
	wrapped->CreateShaderResourceView(vertices.Get(), &srv, srvHeap->GetCPUDescriptorHandleForHeapStart());
	constexpr std::array<UINT16, 7> indices{0, 6, 7, 8, 9, 10, 11};
	ComPtr<ID3D12Resource> indexBuffer;
	D3D12_INDEX_BUFFER_VIEW ib{}, shorterIb{};
	if (indexed) {
		indexBuffer = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
		Check(indexBuffer->Map(0, &noRead, &data));
		memcpy(data, indices.data(), sizeof(indices));
		constexpr std::array<UINT, 4> shorterIndices{0, 6, 7, 8};
		memcpy(static_cast<BYTE *>(data) + 16, shorterIndices.data(), sizeof(shorterIndices));
		indexBuffer->Unmap(0, nullptr);
		ib = {indexBuffer->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
		shorterIb = {indexBuffer->GetGPUVirtualAddress() + 16, sizeof(shorterIndices), DXGI_FORMAT_R32_UINT};
	}
	auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 1024);
	auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto record = [&](List &recording, UINT mode, size_t expectedDraws) {
		auto *list = recording.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		const D3D12_VIEWPORT viewport{0,0,2,1,0,1};
		const D3D12_RECT scissor{0,0,2,1};
		const float black[]{0,0,0,1};
		list->SetPipelineState(pso.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetGraphicsRoot32BitConstant(0, 123, 0);
		ID3D12DescriptorHeap *heaps[]{srvHeap.Get()};
		list->SetDescriptorHeaps(1, heaps);
		list->SetGraphicsRootDescriptorTable(2, srvHeap->GetGPUDescriptorHandleForHeapStart());
		list->SetComputeRootSignature(root.Get());
		list->SetComputeRoot32BitConstant(0, 456, 0);
		list->SetComputeRootUnorderedAccessView(1, proofOutput->GetGPUVirtualAddress());
		list->IASetVertexBuffers(0, 1, &vb);
		if (indexed && mode != 3)
			list->IASetIndexBuffer(&ib);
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
		if (indexed && mode == 4)
			list->IASetIndexBuffer(&shorterIb);
		if (indexed)
			Require(runtime->ia.hasIndexBuffer == (mode != 3) &&
				(mode == 3 || runtime->ia.indexBuffer.SizeInBytes == (mode == 4 ? shorterIb.SizeInBytes : ib.SizeInBytes)),
				"the reachable indexed command tracks the game's current index view");
		DX12IaReplacementExecutorCallbacks callbacks{};
		callbacks.setIndexBuffer = [](ID3D12GraphicsCommandList *nativeList, const D3D12_INDEX_BUFFER_VIEW *view) {
			nativeList->IASetIndexBuffer(view);
		};
		if (mode == 5)
			Require(overrideDraw.hasIndexBuffer && overrideDraw.indexBuffer.BufferLocation != ib.BufferLocation,
				"the command list loads a different mod index resource");
		Require(DX12IaReplacementExecutor::ApplyAndExecute(native, game, {}, &overrideDraw, *runtime, callbacks),
			"execute indirect graphics replacement");
		if (mode == 5)
			Require(runtime->ia.hasIndexBuffer && runtime->ia.indexBuffer.BufferLocation == ib.BufferLocation,
				"temporary mod index binding restores the original tracked view");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {proofOutput.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(proofOutput.Get(), 0, vertices.Get(), 0, sizeof(UINT)); // Reset to vertexIDs[0] == 0.
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
		native->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(proofPipeline.Get()));
		native->Dispatch(1, 1, 1);
		barrier.Transition = {proofOutput.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(readback.Get(), 416, proofOutput.Get(), 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
		for (size_t i = 0; mode != 3 && i < overrideDraw.draws.size(); ++i) {
			const auto &args = *overrideDraw.draws[i].indirect;
			barrier.Transition = {args.arguments.Get(), 0, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
			native->ResourceBarrier(1, &barrier);
			const UINT bytes = indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) + sizeof(UINT) : sizeof(D3D12_DRAW_ARGUMENTS);
			native->CopyBufferRegion(readback.Get(), 256 + bytes * i, args.arguments.Get(), args.offset, bytes);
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
		if (mode == 5) {
			// Same start/count, different IB contents: the mod first triangle
			// painted right. Only the restored game first triangle paints left.
			native->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()));
			native->DrawIndexedInstanced(3, 1, 1, -6, 0);
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			native->ResourceBarrier(1, &barrier);
			dst.PlacedFootprint.Offset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
			native->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			native->ResourceBarrier(1, &barrier);
		}
		Check(list->Close());
	};
	const auto submit = [&](List &recording, std::array<UINT, 2> expected, UINT mode = 0) {
		const bool shorter = mode == 4 || mode == 5;
		ID3D12CommandList *lists[]{recording.list.Get()};
		queue->ExecuteCommandLists(1, lists);
		Drain(device, queue.Get());
		void *mapped = nullptr;
		D3D12_RANGE read{0, mode == 5 ? 520u : 420u}, noWrite{};
		Check(readback->Map(0, &read, &mapped));
		std::array<UINT, 2> pixels{};
		memcpy(pixels.data(), mapped, sizeof(pixels));
		UINT computeToken = 0;
		memcpy(&computeToken, static_cast<const BYTE *>(mapped) + 416, sizeof(computeToken));
		bool correctArguments = true;
		if (expected[0] == 0xff0000ff || mode == 5) {
			const Words expectedArgs[]{left, expected[1] == 0xff00ff00 || shorter ? right : zeroRight, zeroRight, invalid, overflow};
			const auto *args = reinterpret_cast<const UINT *>(static_cast<const BYTE *>(mapped) + 256);
			const UINT stride = indexed ? 6 : 4;
			for (UINT i = 0; i < (indexed ? 5u : 2u); ++i) {
				const bool wordsMatch = std::equal(args, args + (indexed ? 5 : 4), expectedArgs[i].begin());
				const bool guardMatches = !indexed || args[5] == (i < (shorter ? 1u : 3u) ? 1u : 0u);
				if (!wordsMatch || !guardMatches) {
					fprintf(stderr, "mode %u draw %u: %u %u %u %u, first instance %u, indexed count %u\n",
						mode, i, args[0], args[1], args[2], args[3], indexed ? args[4] : 0, indexed ? args[5] : 0);
					correctArguments = false;
				}
				args += stride;
			}
		}
		std::array<UINT, 2> gamePixels{};
		if (mode == 5)
			memcpy(gamePixels.data(), static_cast<const BYTE *>(mapped) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, sizeof(gamePixels));
		readback->Unmap(0, &noWrite);
		Require(mode != 5 || gamePixels == std::array<UINT, 2>{0xff0000ff, 0xff00ff00},
			"the next game draw reads its restored index data");
		Require(computeToken == 456, "the next game CS sees its original root constant and UAV");
		Require(correctArguments, "GPU preserves argument words and rejects out-of-range indexed draws");
		if (pixels != expected)
			fprintf(stderr, "GPU draw returned %08x %08x, expected %08x %08x\n", pixels[0], pixels[1], expected[0], expected[1]);
		Require(pixels == expected, "GPU-written per-draw parameters select the correct pixels");
	};
	List pending(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), consumer(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(pending, 1, 0);
	record(consumer, 2, 0);
	submit(consumer, {0xff000000, 0xff000000});
	if (indexed) {
		List missing(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		record(missing, 3, 5);
		submit(missing, {0xff000000, 0xff000000});
		List rebound(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		record(rebound, 4, 5);
		submit(rebound, {0xff0000ff, 0xff000000}, 4);
	}
	List old(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(old, 0, indexed ? 5 : 2);
	submit(old, {0xff0000ff, 0xff00ff00});
	writeProducer(L"right.cso", zeroRight);
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "F10 reload replaces the second GPU producer");
	DX12HotPathState::Update();
	List fresh(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(fresh, 0, indexed ? 5 : 2);
	submit(fresh, {0xff0000ff, 0xff000000});
	submit(old, {0xff0000ff, 0xff00ff00});
	if (indexed) {
		writeProducer(L"right.cso", right);
		constexpr std::array<UINT, 4> modIndices{0, 9, 10, 11};
		std::ofstream(dir / L"narrow.ib", std::ios::binary).write(reinterpret_cast<const char *>(modIndices.data()), sizeof(modIndices));
		std::ofstream(ini, std::ios::app) << "[CommandListNarrow]\nib=ResourceNarrow\n[ResourceNarrow]\nfilename=narrow.ib\nformat=R32_UINT\n";
		Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "reload a reachable mod IB binding");
		DX12HotPathState::Update();
		List replaced(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		record(replaced, 5, 5);
		submit(replaced, {0xff000000, 0xff00ff00}, 5);
	}
	for (const auto *file : {L"left.cso", L"right.cso", L"zero.cso", L"invalid.cso", L"overflow.cso", L"narrow.ib", L"main.ini"})
		std::filesystem::remove(dir / file);
	std::filesystem::remove(dir);
}

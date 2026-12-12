void TestGpuIndexGate(ID3D12Device *device, bool typed = false)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *object = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &object), "wrap the gated draw device");
	wrapped.Attach(static_cast<ID3D12Device *>(object));

	const auto dir = std::filesystem::current_path() / (L"gpu-index-gate-" + std::to_wstring(GetCurrentProcessId()));
	std::filesystem::create_directories(dir);
	const auto ini = dir / L"main.ini";
	const auto compile = [](std::string_view code, const char *profile) {
		ComPtr<ID3DBlob> shader, errors;
		Check(D3DCompile(code.data(), code.size(), nullptr, nullptr, nullptr, "main", profile, 0, 0, &shader, &errors));
		return shader;
	};
	const std::string gateShaderSource = typed ?
		"Buffer<uint> live:register(t0); Buffer<float4> IniParams:register(t120); RWBuffer<uint> gate:register(u0);"
		"[numthreads(1,1,1)] void main(){"
		"float4 draw=IniParams[1]; uint count; live.GetDimensions(count);"
		"gate[0]=((draw.x==1 || draw.x==4) && count==3 && draw.y==3 && draw.z==0 && draw.w==1 &&"
		"live[0]==0 && live[1]==1 && live[2]==2)?1:0;"
		"gate[1]=0; gate[2]=0; gate[3]=0;}" :
		"ByteAddressBuffer live:register(t0); Buffer<float4> IniParams:register(t120); RWBuffer<uint> gate:register(u0);"
		"[numthreads(1,1,1)] void main(){"
		"float4 draw=IniParams[1];"
		"gate[0]=((draw.x==1 || draw.x==4) && draw.y==3 && draw.z==0 && draw.w==1 &&"
		"live.Load(0)==0 && live.Load(4)==1 && live.Load(8)==2)?1:0;"
		"gate[1]=0; gate[2]=0; gate[3]=0;}";
	const auto gateShader = compile(gateShaderSource, "cs_5_0");
	const char *sample = typed ? "sample ib typed reuse" : "sample ib";
	{
		std::ofstream shader(dir / L"gate.cso", std::ios::binary);
		shader.write(static_cast<const char *>(gateShader->GetBufferPointer()), gateShader->GetBufferSize());
		Require(shader.good(), "write the GPU matcher");
	}

	const auto vertex = compile(
		"float4 main(uint id:SV_VertexID):SV_Position{return float4(id%3==1?3:-1,id%3==2?3:-1,0,1);}", "vs_5_0");
	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> rootBytes;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBytes, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &pipeline);
	pipeline.pRootSignature = root.Get();
	pipeline.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
	pipeline.NumRenderTargets = 0;
	pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	ComPtr<ID3D12PipelineState> pso;
	Check(wrapped->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pso)));
	DX12PsoShaderInfo shaders{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaders) &&
		shaders.hasVS, "register the gate test shader");
	{
		std::ofstream config(ini);
		config << "[Constants]\nglobal $prepare=1\n[ShaderOverrideGpuIndexGate]\nhash=" << std::hex << shaders.vs <<
			"\nrun=CommandListGate\n[CommandListGate]\nif $prepare\nResourceCaptured=" << sample << "\n"
			"run=CustomShaderMatch\nendif\ngpu_draw_gate=ResourceGate\nib=ResourceReplacement\ndrawindexed=6,0,0\n"
			"[ResourceGate]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\ncompute_full_write=1\n"
			"[ResourceReplacement]\ntype=Buffer\nformat=R32_UINT\ndata=000000000100000002000000000000000100000002000000\n"
			"[CustomShaderMatch]\ncs=gate.cso\ncompute_ini_params=local\nlocal $recorded_index=first_index\n"
			"if $recorded_index >= 0\nx1=$recorded_index\nelse\nx1=999\nendif\ny1=index_count\nz1=first_vertex\nw1=instance_count\n"
			"cs-t0=ResourceCaptured\ncs-u0=ResourceGate\ndispatch=1,1,1\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial),
		"load the real gate command path");
	const auto commandSnapshot = SnapshotCommandExecutionRuntimeShared();
	Require(commandSnapshot && std::any_of(commandSnapshot->commandListActionPlans.begin(),
		commandSnapshot->commandListActionPlans.end(), [](const auto &entry) {
			return !entry.second.parameters.empty() && !entry.second.inactiveBranchTargets.empty();
		}), "publish prepared shader slots and branch targets on initial load");
	Require(commandSnapshot && std::any_of(commandSnapshot->commandListActionPlans.begin(),
		commandSnapshot->commandListActionPlans.end(), [&](const auto &entry) {
			return std::any_of(entry.second.indexSamples.begin(), entry.second.indexSamples.end(),
				[&](const auto &op) { return op && op->typed == typed && op->reuse == typed &&
					!_wcsicmp(op->destination.c_str(), L"ResourceCaptured"); });
		}), "the INI load prepares the index sample before recording");
	Require(std::any_of(commandSnapshot->commandListActionPlans.begin(),
		commandSnapshot->commandListActionPlans.end(), [](const auto &entry) {
			return std::any_of(entry.second.runTargets.begin(), entry.second.runTargets.end(),
				[](const auto &target) { return target && !_wcsicmp(target->section.c_str(), L"CustomShaderMatch"); });
		}), "the recording plan resolves the linked compute command before the draw");
	DX12HotPathState::Update();

	const std::array<UINT16, 7> indices16{0, 0, 1, 2, 0, 2, 1};
	const std::array<UINT, 11> indices32{0, 0, 0, 0, 0, 1, 2, 0, 0, 2, 1};
	const auto upload = [&](const void *bytes, size_t size) {
		auto buffer = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, size);
		const D3D12_RANGE noRead{};
		void *data = nullptr;
		Check(buffer->Map(0, &noRead, &data));
		std::memcpy(data, bytes, size);
		buffer->Unmap(0, nullptr);
		return buffer;
	};
	auto packed = upload(indices16.data(), sizeof(indices16));
	auto words = upload(indices32.data(), sizeof(indices32));
	const D3D12_INDEX_BUFFER_VIEW view16{packed->GetGPUVirtualAddress(), sizeof(indices16), DXGI_FORMAT_R16_UINT};
	const D3D12_INDEX_BUFFER_VIEW view32{words->GetGPUVirtualAddress(), sizeof(indices32), DXGI_FORMAT_R32_UINT};
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto results = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
	ComPtr<ID3D12QueryHeap> query;
	Check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&query)));
	const auto callbacks = DX12WrapperRuntimeUtils::MakeDirectIaReplacementCallbacks();
	List gateRecording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	bool reuseRecording = false;

	const auto run = [&](const D3D12_INDEX_BUFFER_VIEW &view, UINT first, bool prepare, UINT64 expected,
		ID3D12Resource *defaultIndex = nullptr) {
		auto *list = gateRecording.list.Get();
		if (reuseRecording) {
			Check(gateRecording.allocator->Reset());
			Check(list->Reset(gateRecording.allocator.Get(), nullptr));
		}
		reuseRecording = true;
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		if (defaultIndex) {
			list->CopyBufferRegion(defaultIndex, 0, words.Get(), 0, view.SizeInBytes);
			D3D12_RESOURCE_BARRIER ready{};
			ready.Transition = {defaultIndex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER};
			list->ResourceBarrier(1, &ready);
		}
		list->SetPipelineState(pso.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetComputeRootSignature(root.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&view);
		if (typed && prepare) {
			DX12CustomComputeSession snapshot;
			Require(DX12CaptureCustomComputeIndices(native, L"ResourceProbe", first, 3, snapshot, nullptr, true),
				"borrow a typed view of three native indices");
			const auto &borrowed = snapshot.snapshots.at(L"resourceprobe");
			const UINT stride = view.Format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
			ID3D12Resource *source = defaultIndex ? defaultIndex : (stride == 2 ? packed.Get() : words.Get());
			Require(borrowed.resource.Get() == DX12WrapperRuntimeUtils::UnwrapResource(source) &&
				borrowed.stride == stride && borrowed.byteWidth == 3 * stride &&
				borrowed.resourceOffset == UINT64(first) * stride && borrowed.format == view.Format,
				"typed reading skips stream output for odd, unaligned ranges");
		}
		MigotoCommandVmUtils::SetGlobal(L"$prepare", prepare ? 1 : 0);
		const auto original = DX12IaDrawInvocation::ForDrawIndexedInstanced(3, 1, first, 0, 0);
		auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
		DX12IaHashState ia;
		DX12ModIaReplacement replacement;
		bool dynamic = false;
		Require(runtime && DX12ModPrepareShaderOverrideReplacement(native, runtime->pipelineState, true, ia, original.Parameters(),
			{}, &replacement, dynamic, false, device), "prepare the configured gated draw");
		if (!replacement.gpuDrawGate || static_cast<bool>(replacement.gpuDrawGate->buffer) != prepare || !dynamic)
			std::fprintf(stderr, "gate: format=%u first=%u declared=%d ready=%d dynamic=%d residentIB=%d streamOutput=%d computeAllowed=%d\n",
				view.Format, first, replacement.gpuDrawGate.has_value(),
				replacement.gpuDrawGate && replacement.gpuDrawGate->buffer, dynamic, runtime->ia.hasIndexBuffer,
				runtime->streamOutputTracked, runtime->independentComputeAllowed);
		Require(replacement.gpuDrawGate && static_cast<bool>(replacement.gpuDrawGate->buffer) == prepare && dynamic,
			"the GPU gate is available only after a direct compute write");
		// Exclude the index-stream sampling pass from the observed geometry.
		list->BeginQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
		const bool handled = DX12IaReplacementExecutor::ApplyAndExecute(native, original, ia, &replacement, *runtime, callbacks);
		Require(handled == prepare, "reject an unavailable GPU gate before emitting replaced draws");
		Require(runtime->ia.hasIndexBuffer && runtime->ia.indexBuffer.BufferLocation == view.BufferLocation &&
			runtime->ia.indexBuffer.SizeInBytes == view.SizeInBytes && runtime->ia.indexBuffer.Format == view.Format,
			"the GPU gate restores the original index view in the command list tracker");
		if (!handled)
			DX12IaReplacementDrawExecutor(native, callbacks).ExecuteOriginalDraw(original);
		// This draw also checks that both predication and the original IA view were restored.
		DX12IaReplacementDrawExecutor(native, callbacks).ExecuteOriginalDraw(original);
		list->EndQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
		list->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, results.Get(), 0);
		Check(list->Close());
		gateRecording.Submit(queue.Get());
		Drain(device, queue.Get());
		void *data = nullptr;
		const D3D12_RANGE range{0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)}, noWrite{};
		Check(results->Map(0, &range, &data));
		const UINT64 triangles = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(data)->IAPrimitives;
		results->Unmap(0, &noWrite);
		if (triangles != expected)
			std::fprintf(stderr, "GPU gate produced %llu triangles, expected %llu\n", triangles, expected);
		Require(triangles == expected, "the GPU chooses exactly one path and leaves the following draw unpredicated");
	};
	run(view16, 1, true, 3);
	run(view16, 4, true, 2);
	run(view32, 4, true, 3);
	run(view32, 8, true, 2);
	run(view32, 4, false, 2);
	if (typed) {
		const auto defaultIndex = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(indices32));
		const D3D12_INDEX_BUFFER_VIEW defaultView{defaultIndex->GetGPUVirtualAddress(), sizeof(indices32), DXGI_FORMAT_R32_UINT};
		run(defaultView, 4, true, 3, defaultIndex.Get());
		const std::array<float, 30> vertices{};
		const auto vertexUpload = upload(vertices.data(), sizeof(vertices));
		const auto vertexBuffer = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(vertices));
		const D3D12_VERTEX_BUFFER_VIEW vertexView{vertexBuffer->GetGPUVirtualAddress(), sizeof(vertices), 40};
		List uploadList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		uploadList.list->CopyBufferRegion(vertexBuffer.Get(), 0, vertexUpload.Get(), 0, sizeof(vertices));
		Check(uploadList.list->Close());
		uploadList.Submit(queue.Get());
		Drain(device, queue.Get());
		List sampleList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = sampleList.list.Get();
		list->SetPipelineState(pso.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetComputeRootSignature(root.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&defaultView);
		list->IASetVertexBuffers(0, 1, &vertexView);
		const auto indexSample = [&](UINT first) {
			DX12CustomComputeSession result;
			Require(DX12CaptureCustomComputeIndices(list, L"ResourceProbe", first, 3, result, nullptr, true, true),
				"sample a default-heap native index range");
			return result.snapshots.at(L"resourceprobe").resource;
		};
		const auto vertexSample = [&] {
			DX12CustomComputeSession result;
			Require(DX12SampleCustomComputeVertexBuffer(wrapped.Get(), list, L"ResourceProbe", vertexView,
				result, nullptr, true), "sample the default-heap vertex stream");
			return result.snapshots.at(L"resourceprobe").resource;
		};
		const auto indexFirst = indexSample(4);
		const auto vertexFirst = vertexSample();
		Require(indexFirst.Get() != DX12WrapperRuntimeUtils::UnwrapResource(defaultIndex.Get()) &&
			vertexFirst.Get() != DX12WrapperRuntimeUtils::UnwrapResource(vertexBuffer.Get()),
			"separate uploads do not authorize guessing the consumer resource state");
		Require(indexSample(4) == indexFirst && indexSample(8) != indexFirst && vertexSample() == vertexFirst,
			"the recorded samples are reusable only for an identical native range");
		const auto overwrite = [&](ID3D12Resource *destination, ID3D12Resource *input, UINT64 size, D3D12_RESOURCE_STATES read) {
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Transition = {destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, read, D3D12_RESOURCE_STATE_COPY_DEST};
			list->ResourceBarrier(1, &toCopy);
			list->CopyBufferRegion(destination, 0, input, 0, size);
			std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
			list->ResourceBarrier(1, &toCopy);
		};
		overwrite(defaultIndex.Get(), words.Get(), sizeof(indices32), D3D12_RESOURCE_STATE_INDEX_BUFFER);
		Require(indexSample(4).Get() == DX12WrapperRuntimeUtils::UnwrapResource(defaultIndex.Get()) &&
			vertexSample() == vertexFirst, "overwriting the index allocation revokes only its snapshots");
		overwrite(vertexBuffer.Get(), vertexUpload.Get(), sizeof(vertices), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		Require(vertexSample().Get() == DX12WrapperRuntimeUtils::UnwrapResource(vertexBuffer.Get()),
			"a local vertex transition supplies proof for reading the native buffer directly");
		Check(list->Close());
		sampleList.Submit(queue.Get());
		Drain(device, queue.Get());
	}

	const auto alternate = compile(
		"float4 main(uint id:SV_VertexID):SV_Position{return float4(id%3==1?3:-1,id%3==2?3:-1,0.25,1);}", "vs_5_0");
	pipeline.VS = {alternate->GetBufferPointer(), alternate->GetBufferSize()};
	ComPtr<ID3D12PipelineState> alternatePso;
	Check(wrapped->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&alternatePso)));
	DX12PsoShaderInfo alternateInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(alternatePso.Get()),
		&alternateInfo) && alternateInfo.vs != shaders.vs, "the alternate pipeline has a different shader hash");
	const auto ibHash = DX12HashIaBufferContentView(view32.BufferLocation, view32.SizeInBytes, 0, view32.Format, 0);
	// Record one indirect command. Ten choices select different instance
	// counts, and a second nonzero argument checks the GPU-written count.
	auto batchSource = std::string("RWBuffer<uint> args : register(u1);") + gateShaderSource;
	batchSource.pop_back();
	batchSource += "gate[0] &= (IniParams[2].y != 0 ? 1 : 0);"
		"for (uint i=0; i<51; ++i) args[i]=0;"
		"float selected=IniParams[2].x;"
		"if (selected >= 0 && selected < 10) {"
		"args[0]=3; args[1]=(uint)selected+1; args[50]=1;"
		"} else if (selected == 10 || selected == 11) {"
		"args[0]=selected==10?3:6; args[1]=1; args[2]=selected==10?7:1; args[50]=2;"
		"} else if (selected == 12) { args[0]=3; args[1]=2; args[50]=1; }"
		"args[5]=3; args[6]=1; }";
	const auto batchShader = compile(batchSource, "cs_5_0");
	{
		std::ofstream shader(dir / L"batch.cso", std::ios::binary);
		shader.write(static_cast<const char *>(batchShader->GetBufferPointer()), batchShader->GetBufferSize());
		Require(shader.good(), "write the GPU indexed draw selector");
		std::ofstream config(ini);
		config << "[Constants]\nglobal $selected=1\nglobal $accept=1\n"
			"[TextureOverrideInactiveGpuIndexGate]\nhash=" << std::hex << ibHash <<
			"\nmatch_indexed_draw=1\nmatch_first_index=4\nmatch_index_count=3\nmatch_instance_count=1\n"
			"match_priority=1\ncs_hash=1111222233334444\nhandling=skip\n"
			"[TextureOverrideGpuIndexGate]\nhash=" << std::hex << ibHash <<
			"\nmatch_indexed_draw=1\nmatch_first_index=4\nmatch_index_count=3\nmatch_instance_count=1\n"
			"ResourceCaptured=" << sample << "\nrun=CustomShaderMatch\ngpu_draw_gate=ResourceGate\n"
			"ib=ResourceReplacement\ndrawindexedinstancedindirect=ResourceDrawArgs,0,10\n"
			"if $selected == 12\ndrawindexedinstancedindirect=ResourceDrawArgs,204,10\nendif\n"
			"[ResourceGate]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\ncompute_full_write=1\n"
			"[ResourceReplacement]\ntype=Buffer\nformat=R32_UINT\ndata=000000000100000002000000000000000100000002000000\n"
			"[ResourceDrawArgs]\ntype=RWBuffer\nformat=R32_UINT\narray=51\ncompute_scope=recording\ncompute_full_write=1\n"
			"[CustomShaderMatch]\ncs=batch.cso\ncompute_ini_params=local\nw86=first_index\nx1=w86\ny1=index_count\nz1=first_vertex\nw1=instance_count\n"
			"x2=$selected\ny2=$accept\ncs-t0=ResourceCaptured\ncs-u0=ResourceGate\ncs-u1=ResourceDrawArgs\ndispatch=1,1,1\n";
	}
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "load an indexed override without a shader override");
	DX12HotPathState::Update();
	const auto rangeSnapshot = SnapshotCommandExecutionRuntimeShared();
	// 4 and 68 collided in the old 64-bit prefilter. Find a real collision
	// for the current filter without relying on a particular hash function.
	const UINT configuredSlot = DX12IndependentIndexedDrawRangeSlot(4, 3);
	UINT collision = 5;
	while (collision < 65536 && DX12IndependentIndexedDrawRangeSlot(collision, 3) != configuredSlot)
		++collision;
	Require(rangeSnapshot && DX12ModMayHaveIndependentIndexedDraw(4, 3) &&
		!DX12ModMayHaveIndependentIndexedDraw(68, 3) &&
		!rangeSnapshot->independentIndexedOverrides.contains(rangeSnapshot->IndexedRangeKey(68, 3)),
		"the expanded prefilter distinguishes the former collision without losing the configured range");
	Require(collision < 65536 && DX12ModMayHaveIndependentIndexedDraw(collision, 3) &&
		rangeSnapshot->independentIndexedOverrides.at(rangeSnapshot->IndexedRangeKey(4, 3)).contains(ibHash) &&
		!rangeSnapshot->independentIndexedOverrides.contains(rangeSnapshot->IndexedRangeKey(collision, 3)),
		"reload publishes exact index ranges even when two ranges share the coarse bit");
	const auto independent = [&](ID3D12PipelineState *state, UINT first, UINT64 triangles) {
		List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = recording.list.Get();
		list->SetPipelineState(state);
		list->SetGraphicsRootSignature(root.Get());
		list->SetComputeRootSignature(root.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&view32);
		list->BeginQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
		list->DrawIndexedInstanced(3, 1, first, 0, 0);
		list->EndQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
		list->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, results.Get(), 0);
		Check(list->Close());
		recording.Submit(queue.Get());
		Drain(device, queue.Get());
		void *data = nullptr;
		const D3D12_RANGE range{0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)}, noWrite{};
		Check(results->Map(0, &range, &data));
		const UINT64 actual = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(data)->IAPrimitives;
		results->Unmap(0, &noWrite);
		if (triangles != actual)
			std::fprintf(stderr, "independent draw first=%u produced %llu triangles, expected %llu\n", first, actual, triangles);
		Require(triangles == actual, "IB and range select the gated draw regardless of shader hash");
	};
	independent(pso.Get(), 4, 2);
	independent(alternatePso.Get(), 4, 2);
	independent(alternatePso.Get(), 8, 1);
	Bunny::IniDocument disabledApply;
	Require(disabledApply.Parse(L"[DX12Gates]\nmod_draw_apply=0\n"), "parse disabled draw apply gate");
	DX12StageGates::Configure(disabledApply, false, true);
	DX12HotPathState::Update();
	Require(DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawCommands) &&
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply), "draw commands remain enabled without applying overrides");
	independent(alternatePso.Get(), 4, 1);
	Bunny::IniDocument enabledApply;
	Require(enabledApply.Parse(L"[DX12Gates]\nmod_draw_apply=1\n"), "parse enabled draw apply gate");
	DX12StageGates::Configure(enabledApply, false, true);
	DX12HotPathState::Update();
	for (unsigned selection = 0; selection < 10; ++selection) {
		MigotoCommandVmUtils::SetGlobal(L"$selected", selection);
		independent(alternatePso.Get(), 4, selection + 1);
	}
	// An invalid record must not suppress a later valid record in the same batch.
	MigotoCommandVmUtils::SetGlobal(L"$selected", 10);
	independent(alternatePso.Get(), 4, 1);
	MigotoCommandVmUtils::SetGlobal(L"$selected", 11);
	independent(alternatePso.Get(), 4, 1);
	// A second command whose argument window cannot be captured falls back to the game draw.
	MigotoCommandVmUtils::SetGlobal(L"$selected", 12);
	independent(alternatePso.Get(), 4, 1);
	MigotoCommandVmUtils::SetGlobal(L"$accept", 0);
	independent(alternatePso.Get(), 4, 1);
	MigotoCommandVmUtils::SetGlobal(L"$accept", 1);
	MigotoCommandVmUtils::SetGlobal(L"$selected", -1);
	independent(alternatePso.Get(), 4, 0);
	std::filesystem::remove(ini);
	std::filesystem::remove(dir / L"batch.cso");
	std::filesystem::remove(dir / L"gate.cso");
	std::filesystem::remove(dir);
}

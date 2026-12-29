// GPU-verified sparse replacement scene, run by dx12_runtime_audit --sparse-draw-scene.
void TestSparseDrawScene(ID3D12Device *device)
{
	constexpr UINT columns = 100, rows = 30, drawCount = columns * rows;
	constexpr UINT pitch = 512;
	const auto checkSetup = [device](HRESULT result, const char *operation) {
		if (FAILED(result)) {
			fprintf(stderr, "sparse scene setup failed at %s\n", operation);
			ComPtr<ID3D12InfoQueue> info;
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info)))) {
				const UINT64 count = info->GetNumStoredMessagesAllowedByRetrievalFilter();
				for (UINT64 i = count > 8 ? count - 8 : 0; i < count; ++i) {
					SIZE_T bytes = 0;
					info->GetMessage(i, nullptr, &bytes);
					std::vector<char> storage(bytes);
					auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
					if (bytes && SUCCEEDED(info->GetMessage(i, message, &bytes)))
						fprintf(stderr, "D3D12: %s\n", message->pDescription);
				}
			}
		}
		Check(result);
	};
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "sparse-scene device wrapper");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	DX12DirectDraw::reserveSlotsAtCreation.store(true, std::memory_order_relaxed);
	DX12DirectDraw::nextHeapReservation.store(DX12DirectDraw::MinimumReservation, std::memory_order_relaxed);

	constexpr char vertex[] =
		"Texture2D<float4> bones:register(t0); Texture2D<float4> nativeKeep:register(t1);"
		"struct V{float4 pos:SV_Position; nointerpolation float2 data:COLOR0; nointerpolation float mat:COLOR1;};"
		"V main(uint id:SV_VertexID, float marker:TEXCOORD0){"
		" uint c=id%3; float4 p=float4(c==1?3:-1,c==2?3:-1,0.25,1); V v;"
		" uint row=id/6; float4 z=bones.Load(int3(2,row,0));"
		" v.pos=float4(dot(bones.Load(int3(0,row,0)),p),dot(bones.Load(int3(1,row,0)),p),"
		" dot(z,p),dot(bones.Load(int3(3,row,0)),p));"
		" v.mat=z.w*nativeKeep.Load(int3(3,17,0)).w;"
		" v.data=float2((id%6)>=3,(id%6)>=3 ? marker : v.mat); return v;}";
	constexpr char pixel[] =
		"struct V{float4 pos:SV_Position; nointerpolation float2 data:COLOR0; nointerpolation float mat:COLOR1;};"
		"float4 main(V v):SV_Target{if(v.data.x>0) return float4(.25,.5+v.data.y,v.mat,.5);"
		"return float4(1,v.data,v.pos.x<100);}";
	constexpr char replacementPixel[] =
		"struct V{float4 pos:SV_Position; nointerpolation float2 data:COLOR0;};"
		"float4 main(V v):SV_Target{return float4(0.25,v.data,v.pos.x<100);}";
	const auto compile = [](const char *source, const char *profile) {
		ComPtr<ID3DBlob> bytecode;
		Check(D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, "main", profile,
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, nullptr));
		return bytecode;
	};
	const auto vs = compile(vertex, "vs_5_0");
	const auto ps = compile(pixel, "ps_5_0");
	const auto replacementPs = compile(replacementPixel, "ps_5_0");
	const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {1, &range};
	parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter, 0, nullptr,
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
	ComPtr<ID3DBlob> rootBytes;
	checkSetup(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBytes, nullptr), "serialize root");
	ComPtr<ID3D12RootSignature> root;
	checkSetup(wrapped->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(), IID_PPV_ARGS(&root)), "create root");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &desc);
	desc.pRootSignature = root.Get();
	auto &blend = desc.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = D3D12_BLEND_OP_ADD;
	blend.SrcBlendAlpha = D3D12_BLEND_ONE;
	blend.DestBlendAlpha = D3D12_BLEND_ZERO;
	blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	const D3D12_INPUT_ELEMENT_DESC markerElement{
		"TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
	desc.InputLayout = {&markerElement, 1};
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	checkSetup(wrapped->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "create PSO");
	DX12PsoShaderInfo shaders{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()), &shaders) &&
		shaders.hasPS, "sparse-scene shader is registered");

	const auto upload = [&](const void *data, size_t size) {
		auto resource = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, size);
		void *mapped = nullptr;
		const D3D12_RANGE noReads{};
		checkSetup(resource->Map(0, &noReads, &mapped), "map upload buffer");
		memcpy(mapped, data, size);
		const D3D12_RANGE written{0, size};
		resource->Unmap(0, &written);
		// The fixture owns these bytes. Publish them directly to the same
		// content store as the game's upload hook, which filters caller modules.
		DX12CacheBufferContentRange(DX12WrapperRuntimeUtils::UnwrapResource(resource.Get()), 0, data, size);
		return resource;
	};
	std::vector<UINT> indices(drawCount * 3);
	for (UINT object = 0; object < drawCount; ++object)
		for (UINT corner = 0; corner < 3; ++corner)
			indices[object * 3 + corner] = object * 6 + corner;
	const auto indexBuffer = upload(indices.data(), indices.size() * sizeof(UINT));
	constexpr UINT indexBytes = 3 * sizeof(UINT);
	std::vector<D3D12_INDEX_BUFFER_VIEW> indexViews(drawCount);
	std::vector<uint32_t> indexHashes(drawCount);
	std::unordered_set<uint32_t> uniqueIndexHashes;
	constexpr UINT bonePitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
	std::vector<std::array<float, bonePitch / sizeof(float)>> bones(drawCount);
	for (UINT object = 0; object < drawCount; ++object) {
		indexViews[object] = {indexBuffer->GetGPUVirtualAddress() + UINT64(object) * indexBytes,
			indexBytes, DXGI_FORMAT_R32_UINT};
		indexHashes[object] = DX12HashIaBufferContentView(indexViews[object].BufferLocation,
			indexBytes, 0, DXGI_FORMAT_R32_UINT, 0);
		Require(indexHashes[object] != 0 && uniqueIndexHashes.insert(indexHashes[object]).second,
			"each object has a distinct resolved index hash");
		bones[object] = {1.f + float(object) / 10000.f,0,0,0, 0,1,0,0,
			0,0,1,float(object % 128) / 255.f, 0,0,0,1};
	}
	const auto boneUpload = upload(bones.data(), bones.size() * sizeof(bones.front()));
	const std::vector<float> markers(drawCount * 6, 0.5f);
	const UINT markerBytes = static_cast<UINT>(markers.size() * sizeof(float));
	const auto originalMarkers = upload(markers.data(), markerBytes);
	std::array<ComPtr<ID3D12Resource>, 10> targetMarkers;
	for (auto &marker : targetMarkers)
		marker = upload(markers.data(), markerBytes);
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC palette{};
	palette.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	palette.Width = 4;
	palette.Height = drawCount;
	palette.DepthOrArraySize = palette.MipLevels = palette.SampleDesc.Count = 1;
	palette.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	ComPtr<ID3D12Resource> boneTexture;
	checkSetup(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &palette, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(&boneTexture)), "create bone palette atlas");
	{
		List uploadList(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		D3D12_TEXTURE_COPY_LOCATION src{DX12WrapperRuntimeUtils::UnwrapResource(boneUpload.Get()),
			D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		src.PlacedFootprint.Footprint = {palette.Format, 4, drawCount, 1, bonePitch};
		const D3D12_TEXTURE_COPY_LOCATION dest{boneTexture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		uploadList.list->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
		D3D12_RESOURCE_BARRIER ready{};
		ready.Transition = {boneTexture.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
		uploadList.list->ResourceBarrier(1, &ready);
		Check(uploadList.list->Close());
		uploadList.Submit(queue.Get());
		Drain(device, queue.Get());
	}
	ComPtr<ID3D12DescriptorHeap> visible;
	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{heapType, drawCount * 2,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	checkSetup(wrapped->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(&visible)), "create palette descriptor heap");
	Require(visible->GetDesc().NumDescriptors == srvHeap.NumDescriptors &&
		DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(visible.Get())->GetDesc().NumDescriptors ==
			srvHeap.NumDescriptors + DX12DirectDraw::MinimumReservation, "reserved tail is hidden from the application");
	{
		DX12DirectDraw::ObserveReservationUse(DX12DirectDraw::MinimumReservation / 2 + 1);
		ComPtr<ID3D12DescriptorHeap> grown;
		const D3D12_DESCRIPTOR_HEAP_DESC compactHeap{heapType, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		checkSetup(wrapped->CreateDescriptorHeap(&compactHeap, IID_PPV_ARGS(&grown)), "create heap after observed tail pressure");
		Require(grown->GetDesc().NumDescriptors == compactHeap.NumDescriptors &&
			DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(grown.Get())->GetDesc().NumDescriptors ==
				compactHeap.NumDescriptors + DX12DirectDraw::MinimumReservation * 2 &&
			DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(visible.Get())->GetDesc().NumDescriptors ==
				srvHeap.NumDescriptors + DX12DirectDraw::MinimumReservation, "tail pressure grows the next heap only");
		DX12DirectDraw::nextHeapReservation.store(DX12DirectDraw::MinimumReservation, std::memory_order_relaxed);
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = palette.Format;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	const auto srvStride = wrapped->GetDescriptorHandleIncrementSize(heapType);
	const auto srvCpu = visible->GetCPUDescriptorHandleForHeapStart();
	const auto srvGpu = visible->GetGPUDescriptorHandleForHeapStart();
	for (UINT slot = 0; slot < srvHeap.NumDescriptors; ++slot)
		wrapped->CreateShaderResourceView(boneTexture.Get(), &srv, {srvCpu.ptr + SIZE_T(slot) * srvStride});

	D3D12_RESOURCE_DESC texture{};
	texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texture.Width = columns;
	texture.Height = rows;
	texture.DepthOrArraySize = texture.MipLevels = texture.SampleDesc.Count = 1;
	texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> target;
	checkSetup(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
		nullptr, IID_PPV_ARGS(&target)), "create scene target");
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	checkSetup(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)), "create RTV heap");
	const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, pitch * rows);
	const auto statsReadback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	ComPtr<ID3D12QueryHeap> queries;
	const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
	checkSetup(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries)), "create statistics query");

	const auto name = "sparse-draw-" + std::to_string(GetCurrentProcessId());
	const std::filesystem::path iniPath = std::filesystem::absolute(name + ".ini");
	const auto writeBinary = [](const std::string &file, const void *data, size_t size) {
		std::ofstream stream(file, std::ios::binary);
		stream.write(static_cast<const char *>(data), size);
		Require(stream.good(), "write sparse-scene resource");
	};
	const UINT newIndices[]{3,4,5};
	float newBones[]{1,0,0,0, 0,1,0,0, 0,0,1,0.5f, 0,0,0,1};
	writeBinary(name + ".ib", newIndices, sizeof(newIndices));
	const auto writeBones = [&](const std::string &suffix, UINT imageRows = 1) {
		const uint32_t magic = DX12ResourceDumpDdsUtils::DDS_MAGIC;
		DX12ResourceDumpDdsHeader dds{};
		dds.size = sizeof(dds);
		dds.flags = 0x100fu;
		dds.width = 4;
		dds.height = imageRows;
		dds.mipMapCount = 1;
		dds.pitchOrLinearSize = sizeof(newBones);
		dds.caps = 0x1000;
		dds.ddspf = {sizeof(DX12ResourceDumpDdsPixelFormat), 0x4, 116, 0, 0, 0, 0, 0};
		std::ofstream image(name + suffix, std::ios::binary);
		image.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
		image.write(reinterpret_cast<const char *>(&dds), sizeof(dds));
		for (UINT row = 0; row < imageRows; ++row)
			image.write(reinterpret_cast<const char *>(newBones), sizeof(newBones));
		Require(image.good(), "write sparse-scene bone palette DDS");
	};
	writeBones(".dds");
	newBones[11] = 0.25f;
	writeBones("-second.dds");
	newBones[11] = 0.5f;
	writeBones("-caller.dds", drawCount);
	writeBinary(name + ".cso", replacementPs->GetBufferPointer(), replacementPs->GetBufferSize());
	const auto markerCs = compile(
		"StructuredBuffer<float> pose:register(t0); RWStructuredBuffer<float> result:register(u0);"
		"[numthreads(6,1,1)] void main(uint3 id:SV_DispatchThreadID){result[id.x]=pose[id.x];}", "cs_5_0");
	writeBinary(name + "-palette.cso", markerCs->GetBufferPointer(), markerCs->GetBufferSize());

	// Both cases submit through the actual wrapper. The control drops only
	// the compiled candidate table on this test's local command list.
	constexpr std::tuple<UINT, bool, bool, bool> cases[]{{0, false, false, false}, {10, false, false, false},
		{10, true, false, false}, {100, true, false, false}, {10, true, true, false}, {10, true, true, true}};
	for (const auto &[selected, prefiltered, directCaller, rejectOne] : cases) {
		const UINT interval = selected ? drawCount / selected : drawCount + 1;
		const bool smallPaletteTable = selected == targetMarkers.size() && prefiltered && !directCaller;
		const UINT directBefore = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		const UINT writesBefore = DX12DirectDraw::auditedSlotWrites.load(std::memory_order_relaxed);
		if (directCaller) {
			Bunny::IniDocument gates;
			Require(gates.Parse(L"[DX12Gates]\ndescriptor_logical=0\ndescriptor_mirror=0\n"
				L"mod_draw_srv_legacy=0\nmod_draw_srv_direct=1\nmod_draw_srv_direct_strict=1\n"), "parse direct-only gates");
			DX12StageGates::Configure(gates, false, true);
			Require(!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorLogical) &&
				!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorMirror) &&
				!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) &&
				DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect) &&
				DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvStrict), "direct SRV bindings can run with both ledgers off");
			constexpr auto replacement = DX12HotPathState::FLAG_DRAW_SRV_SLOT_REPLACEMENT;
			Require(!DX12HotPathState::NeedsTextureHashTracking(replacement),
				"fixed-slot replacements do not track native texture content without logical descriptors");
			Require(DX12HotPathState::NeedsTextureHashTracking(replacement | DX12HotPathState::FLAG_HUNT_ENABLED),
				"hunting can still request native texture hashes");
		}
		const bool diagnosticLog = smallPaletteTable && DX12DiagLog::Open();
		{
			std::ofstream ini(iniPath);
			if (selected) {
				ini << "[ShaderOverrideScene]\nhash=" << std::hex << shaders.ps
					<< "\nchecktextureoverride=ib\n"
					<< "[CustomShaderScene]\nscope=caller\nps=" << name << ".cso\ndrawindexedinstanced=auto\n"
					<< "[ResourceIndices]\ntype=Buffer\nformat=R32_UINT\nfilename=" << name << ".ib\n"
						<< "[ResourceBones]\nfilename=" << name << (directCaller ? "-caller.dds\n" : ".dds\n");
				if (directCaller)
					ini << "[ResourceSavedPalette]\n[CommandListSparseDirectCaller]\nvs-t0=ResourceBones\n"
						"run=CommandListSavePalette\nvs-t0=null\nvs-t0=ResourceSavedPalette\n"
						<< (rejectOne ? "vs-t1=null\n" : "") << "drawindexed=from_caller\n"
						"[CommandListSavePalette]\nResourceSavedPalette=ref vs-t0\n";
				if (rejectOne)
					ini << "[CommandListSparseInvalidCaller]\nvs-t63=ResourceBones\ndrawindexed=from_caller\n";
				if (smallPaletteTable) {
					ini << "[CustomShaderSparsePalette]\ncs=" << name << "-palette.cso\n"
						"cs-t0=ResourceSparseNativePalette\ncs-u0=ResourceSparseSkinned\ndispatch=1,1,1\n"
						"[ResourceSparseNativePalette]\ntype=StructuredBuffer\nstride=4\n"
						"[ResourceSparseSkinned]\ntype=RWStructuredBuffer\nstride=4\narray=6\ncompute_scope=recording\n"
						"[ResourceBonesSecond]\nfilename=" << name << "-second.dds\n"
						"[CommandListSparseDrawPair]\nvs-t0=ResourceBones\ndrawindexed=3,0,0\n"
						"vs-t0=ResourceBonesSecond\ndrawindexed=3,0,0\n"
						"[CommandListSparseTwo]\nvs-t0=ResourceBones\nvs-t1=ResourceBonesSecond\ndrawindexed=3,0,0\n"
						"[CommandListSparseShared]\nvs-t0=ResourceBones\ndrawindexed=3,0,0\n"
						"vs-t0=ResourceBonesSecond\ndrawindexed=3,0,0\ndrawindexed=3,0,0\n";
				}
				for (UINT object = 0; object < drawCount; object += interval) {
					ini << "[TextureOverrideObject" << std::dec << object << "]\nhash=" << std::hex << indexHashes[object]
						<< '\n';
					if (directCaller) {
						const bool otherPass = rejectOne && object == interval;
						ini << "match_first_index=0\nmatch_index_count=3\nif draw_rt_count() == " << (otherPass ? 0 : 1)
							<< " && !ps_declares_texture(0)"
							<< "\n    run_direct_draw_batch="
							<< (rejectOne && object == 0 ? "CommandListSparseInvalidCaller\n" : "CommandListSparseDirectCaller\n")
							<< "endif\n";
						continue;
					}
					if (smallPaletteTable)
						ini << "ResourceSparseNativePalette=copy palette vb0\nrun=CustomShaderSparsePalette\n"
							"if compute_dispatch_succeeded\nvb0=ResourceSparseSkinned\n";
					ini << "handling=skip\nib=ResourceIndices\n";
					if (smallPaletteTable)
						ini << "run_direct_draw_batch=CommandListSparseDrawPair\nendif\n";
					else
						ini << "vs-t0=ResourceBones\nrun=CustomShaderScene\n";
				}
			}
			Require(ini.good(), "write sparse-scene INI");
		}
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "load sparse-scene INI");
		DX12ConfigureNativePaletteTracking(smallPaletteTable);
		DX12ModRefreshRuntimeStateAfterReload();

		std::vector<double> samples;
		using Clock = std::chrono::steady_clock;
		std::array<Clock::duration, 2> bindingTime{}, drawTime{};
		List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
		Require(runtime != nullptr, "get sparse-scene command list state");
		UINT passthrough = 0;
		for (UINT frame = 0; frame < 28; ++frame) {
			if (frame) {
				Check(commands.allocator->Reset());
				Check(commands.list->Reset(commands.allocator.Get(), nullptr));
			}
			commands.list->SetPipelineState(pipeline.Get());
			if (selected && !directCaller)
				Require(static_cast<bool>(runtime->drawDecision.indexedDrawCandidates), "compile indexed candidate table");
			if (!prefiltered)
				runtime->drawDecision.indexedDrawCandidates.reset();
			commands.list->SetGraphicsRootSignature(root.Get());
			ID3D12DescriptorHeap *heaps[]{visible.Get()};
			commands.list->SetDescriptorHeaps(1, heaps);
			commands.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			commands.list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
			const float clear[4]{0,0,0,0};
			native->ClearRenderTargetView(rtv, clear, 0, nullptr);
			const D3D12_RECT scissor{0,0,columns,rows};
			native->RSSetScissorRects(1, &scissor);
			const bool validate = frame == 27;
			if (validate)
				native->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
#if defined(DX12_RELEASE_TIMING)
			unsigned traceId = 0;
			if (validate) {
				Check(SetThreadDescription(GetCurrentThread(), L"SparseDrawSceneAudit"));
				DX12SubmitWakeTrace::Arm(L"SparseDrawSceneAudit", 10000, true);
				traceId = DX12SubmitWakeTrace::Active.load(std::memory_order_relaxed);
				Require(traceId != 0, "arm sparse-scene passthrough counter");
			}
#endif
			const auto start = Clock::now();
			for (UINT object = 0; object < drawCount; ++object) {
				const bool targetObject = selected && object % interval == 0;
				const auto bindStart = validate ? Clock::now() : Clock::time_point{};
				const D3D12_VIEWPORT viewport{float(object % columns), float(object / columns), 1,1,0,1};
				native->RSSetViewports(1, &viewport);
				commands.list->IASetIndexBuffer(&indexViews[object]);
				commands.list->SetGraphicsRootDescriptorTable(0, {srvGpu.ptr + UINT64(object) * 2 * srvStride});
				auto *original = originalMarkers.Get();
				if (smallPaletteTable && targetObject) {
					original = targetMarkers[object / interval].Get();
					DX12DescriptorSummary output{};
					output.kind = "UAV";
					output.resource = DX12WrapperRuntimeUtils::UnwrapResource(original);
					output.gpuVirtualAddress = original->GetGPUVirtualAddress();
					output.viewSize = markerBytes;
					output.structureByteStride = sizeof(float);
					const auto *values = reinterpret_cast<const unsigned char *>(markers.data());
					DX12PublishNativeDrawPalette(output, DX12ModGetReloadGenerationFast(),
						sizeof(float), {values, values + 6 * sizeof(float)});
				}
				const D3D12_VERTEX_BUFFER_VIEW originalVertex{original->GetGPUVirtualAddress(), markerBytes, sizeof(float)};
				commands.list->IASetVertexBuffers(0, 1, &originalVertex);
				if (validate && smallPaletteTable && targetObject) {
					DX12NativeDrawPaletteUpload view;
					Require(DX12AcquireNativeDrawPalette(device, originalVertex, &view),
						"the target draw has its own palette sample");
					Require(runtime->ia.hasVertexBuffer[0] &&
						runtime->ia.vertexBuffers[0].BufferLocation == originalVertex.BufferLocation,
						"the matched draw can read the resident original vertex view");
					if (object == 0) {
						const UINT before = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
						DX12ModIaReplacement largeGroup;
						Require(RunNamedCommandList(device, native, L"CommandListSparseShared", &largeGroup, nullptr) &&
							largeGroup.draws.size() == 3 && largeGroup.draws[1].orderedSrvPatches &&
							largeGroup.draws[1].orderedSrvPatches == largeGroup.draws[2].orderedSrvPatches,
							"consecutive draws share the current immutable patch list");
						const auto second = largeGroup.draws.back();
						largeGroup.draws.resize(128, second);
						// Equal contents in a separate allocation start a new run on both sides.
						largeGroup.draws[32].orderedSrvPatches =
							std::make_shared<DX12DirectDrawPatchList>(*second.orderedSrvPatches);
						largeGroup.draws[64] = largeGroup.draws.front();
						DX12OrderedDrawBatch batch;
						Require(DX12ModPrepareDirectDrawGroup(native, largeGroup, 0, largeGroup.draws.size(), batch) &&
							static_cast<bool>(batch.direct), "prepare a 128-draw direct batch with both texture bindings");
						size_t reused = 0;
						const auto handles = DX12AuditDirectDrawRows(*batch.direct, reused);
						Require(handles.size() == 128 && reused == 122 && handles[0].ptr && handles[1].ptr &&
							handles[0].ptr != handles[1].ptr, "resolve six runs and keep both descriptors live");
						for (size_t i = 0; i < handles.size(); ++i)
							Require(handles[i].ptr == handles[i == 0 || i == 64 ? 0 : 1].ptr,
								"reuse handles only within each run of shared patches");

						// Missing patches fall back to the original table, never to the
						// previous row's replacement for that slot.
						DX12ModIaReplacement two;
						Require(RunNamedCommandList(device, native, L"CommandListSparseTwo", &two, nullptr) &&
							two.draws.size() == 1 && two.draws.front().orderedSrvPatches &&
							two.draws.front().orderedSrvPatches->size() == 2, "two direct SRV patches");
						const DX12DirectDrawPatches both = *two.draws.front().orderedSrvPatches;
						const DX12DirectDrawPatches one = *second.orderedSrvPatches;
						const DX12DirectDrawPatches none{};
						const std::array<DX12DirectDrawPatches, 6> rows{both, one, one, none, none, both};
						DX12OrderedDrawBatch partial;
						Require(DX12PrepareDirectDrawBatch(device, native, rows, partial) && partial.direct,
							"prepare mixed patch coverage");
						const auto table = DX12AuditDirectDrawRows(*partial.direct, reused);
						Require(table.size() == 12 && reused == 2 && table[0].ptr && table[1].ptr &&
							table[0].ptr != table[2].ptr && table[2].ptr == table[4].ptr &&
							table[3].ptr == srvGpu.ptr + srvStride && table[5].ptr == table[3].ptr &&
							table[6].ptr == srvGpu.ptr && table[7].ptr == table[3].ptr &&
							table[8].ptr == table[6].ptr && table[9].ptr == table[7].ptr &&
							table[10].ptr == table[0].ptr && table[11].ptr == table[1].ptr,
							"full, partial, repeated, original and restored descriptor rows");

						// Same start address with a longer span must still validate its tail.
						auto invalid = *second.orderedSrvPatches;
						invalid.push_back(invalid.front());
						invalid.back().binding.tableHeap = nullptr;
						const DX12DirectDrawPatches full = invalid;
						const std::array<DX12DirectDrawPatches, 2> spans{full.first(1), full};
						DX12OrderedDrawBatch rejected;
						Require(!DX12PrepareDirectDrawBatch(device, native, spans, rejected) && !rejected.direct,
							"a changed patch count cannot bypass heap validation");
						Require(DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed) == before + 2,
							"only the two valid preparation probes add batches");
					}
				}
				if (validate) {
					const UINT64 flags = DX12HotPathState::HookWorkFlags;
					const bool forward = DX12DrawHookFlow::CanForwardBoundIndexedDraw(runtime, flags, 3, 0);
					if (forward)
						++passthrough;
					if (prefiltered && !targetObject && !forward && object == 1)
						fprintf(stderr, "index passthrough proof missing: flags=%llx hasIndex=%d absent=%d hash=%08x/%08x resolve=%llu/%llu reload=%llu/%llu\n",
							flags, runtime->ia.hasIndexBuffer, runtime->ia.indexCandidateAbsent,
							runtime->ia.indexBufferHash, runtime->ia.indexCandidateHash,
							runtime->ia.indexBufferHashResolveGeneration, DX12GetIaHashResolveGeneration(),
							runtime->ia.indexCandidateReloadGeneration, DX12ModGetReloadGenerationFast());
					Require(!DX12DrawHookFlow::CanForwardBoundIndexedDraw(runtime, flags, 2, 1),
						"a draw of an index subrange keeps the regular matcher");
				}
				const auto drawStart = validate ? Clock::now() : Clock::time_point{};
				commands.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
				if (validate) {
					const auto drawEnd = Clock::now();
					bindingTime[targetObject] += drawStart - bindStart;
					drawTime[targetObject] += drawEnd - drawStart;
				}
			}
			const auto end = Clock::now();
			if (frame >= 4 && !validate)
				samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
			if (validate) {
				native->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
				native->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, statsReadback.Get(), 0);
				D3D12_RESOURCE_BARRIER barrier{};
				barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
				native->ResourceBarrier(1, &barrier);
				D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
				dst.PlacedFootprint.Footprint = {texture.Format, columns, rows, 1, pitch};
				const D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
				native->CopyTextureRegion(&dst, 0,0,0, &src, nullptr);
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
				native->ResourceBarrier(1, &barrier);
			}
			Check(commands.list->Close());
			ID3D12CommandList *batch[]{native};
			const auto ticket = DX12SubmitWakeTrace::Begin();
			queue->ExecuteCommandLists(1, batch);
#if defined(DX12_RELEASE_TIMING)
			if (traceId) {
				DX12SubmitWakeTrace::End(ticket, DX12SubmitWakeTrace::Operation::Submit, queue.Get(), 0);
				DX12SubmitWakeTrace::Status(true);
				const auto events = DX12SubmitWakeTrace::Read(traceId, 0);
				constexpr std::string_view field = "\"stage\":\"Draw.IndexBindingPassthrough\",\"calls\":";
				const auto pos = events.find(field);
				const UINT measured = pos == std::string::npos ? 0 :
					static_cast<UINT>(std::stoul(events.substr(pos + field.size())));
				Require(measured == passthrough, "the recorded route agrees with the bound-index decision");
			}
#endif
			Drain(device, queue.Get());
		}

		void *mapped = nullptr;
		const D3D12_RANGE read{0, pitch * rows};
		Check(readback->Map(0, &read, &mapped));
		UINT unchanged = 0, replaced = 0, incorrect = 0;
		for (UINT object = 0; object < drawCount; ++object) {
			const auto *row = reinterpret_cast<const UINT *>(static_cast<const char *>(mapped) + (object / columns) * pitch);
			const UINT pixelValue = row[object % columns];
			const bool targetObject = selected && object % interval == 0;
			const auto channelMatches = [pixelValue](unsigned shift, int expected) {
				return std::abs(static_cast<int>((pixelValue >> shift) & 255) - expected) <= 1;
			};
			const bool pairOutput = channelMatches(0, 48) && channelMatches(8, 191) &&
				channelMatches(16, 64) && channelMatches(24, 128);
			const bool callerOutput = rejectOne ? pixelValue == 0xff0000ffu :
				(pixelValue == 0xff8000ffu || pixelValue == 0xff7f00ffu);
			const bool legacyOutput = pixelValue == 0xff80ff40u || pixelValue == 0xff7fff40u;
			if (rejectOne && object == 0 && pixelValue == 0)
				continue;
			const bool otherPass = rejectOne && object == interval;
			if (targetObject && !otherPass && (smallPaletteTable ? pairOutput : directCaller ? callerOutput : legacyOutput))
				++replaced;
			else if ((!targetObject || otherPass) && pixelValue == (0xff0000ffu | ((object % 128u) << 16)))
				++unchanged;
			else {
				if (!incorrect)
					fprintf(stderr, "first incorrect sparse-scene pixel: object %u selected %u color %08x\n", object, selected, pixelValue);
				++incorrect;
			}
		}
		const D3D12_RANGE noWrites{};
		readback->Unmap(0, &noWrites);
		const D3D12_RANGE readStats{0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)};
		Check(statsReadback->Map(0, &readStats, &mapped));
		const auto stats = *static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(mapped);
		const auto primitives = stats.IAPrimitives;
		statsReadback->Unmap(0, &noWrites);
		std::sort(samples.begin(), samples.end());
		printf("objects=%u configured=%u prefiltered=%u passthrough=%u replaced=%u untouched=%u incorrect=%u IA primitives=%llu CPU record median=%.3f ms p95=%.3f ms\n",
			drawCount, selected, prefiltered ? 1u : 0u, passthrough, replaced, unchanged, incorrect, primitives, samples[samples.size() / 2],
			samples[(95 * samples.size() + 99) / 100 - 1]);
		const auto ms = [](Clock::duration elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
		printf("one instrumented frame: untargeted binding=%.3f ms drawing=%.3f ms; targeted binding=%.3f ms drawing=%.3f ms\n",
			ms(bindingTime[0]), ms(drawTime[0]), ms(bindingTime[1]), ms(drawTime[1]));
		const UINT expectedReplaced = selected - (rejectOne ? 2u : 0u);
		Require(!incorrect && replaced == expectedReplaced && unchanged == drawCount - selected + rejectOne,
			"GPU output changed only for the selected draws and shader passes");
		Require(primitives == drawCount + (smallPaletteTable ? selected : 0) - rejectOne,
			"the GPU processes exactly two triangles only for batched targets");
		Require(directCaller || passthrough == (prefiltered ? drawCount - selected : 0),
			"the production fast path proves exactly the nonmatching indexed draws");
		if (smallPaletteTable) {
			Require(stats.CSInvocations == selected * 6, "one skin dispatch per matching object");
			const UINT direct = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed) - directBefore;
			const UINT writes = DX12DirectDraw::auditedSlotWrites.load(std::memory_order_relaxed) - writesBefore;
			// The large and partial table probes prepare batches without issuing draws.
			Require(direct == 28 * selected + 2 && writes == 2, "all groups use direct binding and reuse two initialized slots");
			printf("10 targets per frame, %u direct pairs, %u Mod slot writes; 2990 untouched\n", direct - 2, writes);
		}
		if (directCaller) {
			const UINT direct = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed) - directBefore;
			const UINT writes = DX12DirectDraw::auditedSlotWrites.load(std::memory_order_relaxed) - writesBefore;
			printf("without descriptor ledgers: %u direct calls, %u Mod slot writes; %llu primitives per frame\n",
				direct, writes, primitives);
			Require(direct == 28 * expectedReplaced && writes == (rejectOne ? 2u : 1u),
				"guarded direct draws skip invalid slots and leave other shader passes native");
		}
		if (diagnosticLog)
			DX12DiagLog::Close();
	}
	{
		constexpr std::array<float, 30> rows{
			1, 2, 3, 0, 0, 1, 1, 0, 0, 1,
			-4, 5, 6, 0, 1, 0, 1, 0, 0, -1,
			7, -8, 9, 1, 0, 0, 0, 1, 0, 1};
		const auto source = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(rows));
		const auto result = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(rows));
		void *bytes = nullptr;
		const D3D12_RANGE empty{0, 0};
		const D3D12_RANGE full{0, sizeof(rows)};
		Check(source->Map(0, &empty, &bytes));
		std::memcpy(bytes, rows.data(), sizeof(rows));
		source->Unmap(0, &full);
		List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		commands.list->SetPipelineState(pipeline.Get());
		commands.list->SetGraphicsRootSignature(root.Get());
		commands.list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
		commands.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VERTEX_BUFFER_VIEW packed{source->GetGPUVirtualAddress(), static_cast<UINT>(sizeof(rows)), 40};
		commands.list->IASetVertexBuffers(0, 1, &packed);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		const UINT copies = DX12DirectDraw::auditedVertexSampleCopies.load(std::memory_order_relaxed);
		auto sampled = DX12SampleDrawVertexRows(device, native, packed);
		Require(sampled.Get() != nullptr, "record an IA-only native stream sample");
		Require(DX12DirectDraw::auditedVertexSampleCopies.load(std::memory_order_relaxed) == copies + 1,
			"tracked upload vertex buffers are snapshotted without a stream-output draw");
		D3D12_RESOURCE_BARRIER read{};
		read.Transition = {sampled.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &read);
		native->CopyBufferRegion(result.Get(), 0, sampled.Get(), 0, sizeof(rows));
		Check(commands.list->Close());
		ID3D12CommandList *submitted[]{native};
		queue->ExecuteCommandLists(1, submitted);
		Drain(device, queue.Get());
		Check(result->Map(0, &full, &bytes));
		const bool exact = std::memcmp(bytes, rows.data(), sizeof(rows)) == 0;
		result->Unmap(0, &empty);
		Require(exact, "the GPU sampled the exact position, normal and tangent bytes without rasterizing");
		printf("native vertex stream sampling matched all %zu bytes\n", sizeof(rows));
	}
	{
		// Keep expression reads outside the timing samples. Only the replacement
		// DDS has one row, so the native atlas can never satisfy this rule.
		// The game can change t1 independently of t0. The unused t2 table is
		// never bound and must not block a draw or require a dummy descriptor.
		const D3D12_DESCRIPTOR_RANGE ranges[]{
			{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
			{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0},
			{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 0}};
		D3D12_ROOT_PARAMETER shared[]{parameter, parameter, parameter};
		for (UINT i = 0; i < ARRAYSIZE(shared); ++i) {
			shared[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			shared[i].DescriptorTable = {1, &ranges[i]};
		}
		auto deniedDesc = rootDesc;
		deniedDesc.NumParameters = ARRAYSIZE(shared);
		deniedDesc.pParameters = shared;
		deniedDesc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
		ComPtr<ID3DBlob> encoded;
		ComPtr<ID3D12RootSignature> deniedRoot;
		Check(D3D12SerializeRootSignature(&deniedDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr));
		Check(wrapped->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&deniedRoot)));
		auto deniedPipelineDesc = desc;
		deniedPipelineDesc.pRootSignature = deniedRoot.Get();
		ComPtr<ID3D12PipelineState> deniedPipeline;
		Check(wrapped->CreateGraphicsPipelineState(&deniedPipelineDesc, IID_PPV_ARGS(&deniedPipeline)));
		List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = commands.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		const auto canQueue = [&] {
			const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Vertex, 0};
			std::shared_ptr<DX12DirectDrawPatchList> patches;
			return DX12QueueDirectDrawTexture(device, native, target, L"null", DX12ModGetReloadGenerationFast(), patches);
		};
		list->SetPipelineState(deniedPipeline.Get());
		list->SetGraphicsRootSignature(deniedRoot.Get());
		list->SetDescriptorHeaps(1, visible.GetAddressOf());
		list->SetGraphicsRootDescriptorTable(0, srvGpu);
		wrapped->CreateShaderResourceView(nullptr, &srv, {srvCpu.ptr + 2 * SIZE_T(srvStride)});
		const D3D12_GPU_DESCRIPTOR_HANDLE nullKeep{srvGpu.ptr + 2 * UINT64(srvStride)};
		list->SetGraphicsRootDescriptorTable(1, nullKeep);
		Require(canQueue(), "the direct-only game table is initially observed");
		ComPtr<ID3D12DescriptorHeap> alternate;
		const D3D12_DESCRIPTOR_HEAP_DESC other{heapType, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		Check(wrapped->CreateDescriptorHeap(&other, IID_PPV_ARGS(&alternate)));
		list->SetDescriptorHeaps(1, alternate.GetAddressOf());
		list->SetDescriptorHeaps(1, visible.GetAddressOf());
		Require(!canQueue(), "returning to the original heap does not resurrect direct t0");
		list->SetGraphicsRootDescriptorTable(1, nullKeep);
		Require(!canQueue(), "rebinding t1 cannot revive t0 on the original heap");
		list->SetGraphicsRootDescriptorTable(0, srvGpu);
		Require(canQueue(), "direct t0 resumes after its own rebind");
		std::ofstream(iniPath) << "[Constants]\nglobal $idle=1\n";
		Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "pause direct tracking");
		DX12ModRefreshRuntimeStateAfterReload();
		list->SetGraphicsRootSignature(root.Get());
		list->SetGraphicsRootDescriptorTable(0, srvGpu);
		// The blue channel needs both the replacement t0 and the live t1.
		// Replaying the pre-F10 null t1 would erase it.
		list->SetGraphicsRootSignature(deniedRoot.Get());
		list->SetGraphicsRootDescriptorTable(1, {srvGpu.ptr + srvStride});
		std::ofstream(iniPath) << "[Constants]\nglobal $direct_hit=0\nglobal $direct_null=0\nglobal $direct_miss=0\nglobal $direct_denied=0\n"
			"[ShaderOverrideScene]\nhash=" << std::hex << shaders.ps << "\nchecktextureoverride=ib\n"
			"[TextureOverrideObject]\nhash=" << indexHashes.front() << "\nmatch_index_count=3\n"
			"run_direct_draw_batch=CommandListDirectFilter\n"
			"[TextureOverrideSingleRow]\nmatch_width=4\nmatch_height=1\nfilter_index=7.25\n"
			"[ResourceSingleRow]\nfilename=" << name << ".dds\n"
			"[ResourceAtlas]\nfilename=" << name << "-caller.dds\n"
			"[CommandListDirectFilter]\nvs-t0=ResourceSingleRow\n"
			"$direct_hit=vs-t0 == 7.25 && vs-t0->tocandidate == 1\n"
			"vs-t0=null\n$direct_null=vs-t0 === -0.0 && vs-t0->tocandidate == 0\n"
			"vs-t0=ResourceAtlas\n$direct_miss=vs-t0 === 0.0 && vs-t0->tocandidate == 0\n"
			"ps-t0=ResourceSingleRow\n$direct_denied=ps-t0 === -0.0 && ps-t0->tocandidate == 0 && ps-t0->height == 1\n"
			"drawindexed=from_caller\n";
		Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load direct SRV filter rules");
		DX12ModRefreshRuntimeStateAfterReload();
		list->SetPipelineState(deniedPipeline.Get());
		Require(!canQueue(), "direct SRV writes cannot reuse tables from before F10");
		list->SetGraphicsRootSignature(deniedRoot.Get());
		list->SetDescriptorHeaps(1, visible.GetAddressOf());
		Require(!canQueue(), "a repeated signature and heap do not rebind the direct table");
		list->SetGraphicsRootDescriptorTable(0, srvGpu);
		Require(canQueue(), "the direct table is usable after a complete rebind with logical views disabled");
		list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&indexViews.front());
		const D3D12_VERTEX_BUFFER_VIEW markerView{originalMarkers->GetGPUVirtualAddress(), markerBytes, sizeof(float)};
		list->IASetVertexBuffers(0, 1, &markerView);
		const float clear[4]{};
		native->ClearRenderTargetView(rtv, clear, 0, nullptr);
		const D3D12_RECT scissor{0, 0, 3, 1};
		list->RSSetScissorRects(1, &scissor);
		const auto pixelAt = [&](float x) {
			const D3D12_VIEWPORT viewport{x, 0, 1, 1, 0, 1};
			list->RSSetViewports(1, &viewport);
			list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		};
		const UINT before = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		pixelAt(0);
		Require(DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed) == before + 1,
			"filter reads preserve the direct batch with descriptor ledgers disabled");
		pixelAt(1);
		list->SetGraphicsRootDescriptorTable(1, nullKeep);
		pixelAt(2);
		D3D12_RESOURCE_BARRIER copy{};
		copy.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &copy);
		D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		dst.PlacedFootprint.Footprint = {texture.Format, columns, rows, 1, pitch};
		const D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		native->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		Check(list->Close());
		ID3D12CommandList *submitted[]{DX12WrapperRuntimeUtils::UnwrapCommandList(list)};
		queue->ExecuteCommandLists(1, submitted);
		Drain(device, queue.Get());
		Require(DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed) == before + 3,
			"a repeated draw and the fully rebound draw both retain the direct path");
		const D3D12_RANGE pixels{0, 3 * sizeof(UINT)}, noWrites{};
		void *mapped = nullptr;
		Check(readback->Map(0, &pixels, &mapped));
		const auto *rgba = static_cast<const UINT *>(mapped);
		const auto blue = [](UINT pixel) { return pixel == 0xff8000ffu || pixel == 0xff7f00ffu; };
		const bool preserved = blue(rgba[0]) && blue(rgba[1]);
		const bool rebound = rgba[2] == 0xff0000ffu;
		readback->Unmap(0, &noWrites);
		Require(preserved && rebound, "direct t0 writes preserve the live t1 through F10 until the game explicitly rebinds it");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$direct_hit") == 1,
			"filter and candidate read the queued direct texture before drawing");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$direct_null") == 1,
			"unbinding a direct texture immediately returns negative zero and no candidate");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$direct_miss") == 1,
			"rebinding a nonmatching direct texture returns positive zero and no candidate");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$direct_denied") == 1,
			"a denied direct assignment preserves the logical input without patching the shared game slot");
	}
	for (const auto &extension : {".ini", ".ib", ".dds", ".cso"})
		std::filesystem::remove(name + extension);
	std::filesystem::remove(name + "-palette.cso");
	std::filesystem::remove(name + "-second.dds");
	std::filesystem::remove(name + "-caller.dds");
	DX12DirectDraw::reserveSlotsAtCreation.store(false, std::memory_order_relaxed);
}

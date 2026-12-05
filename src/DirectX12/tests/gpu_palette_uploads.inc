void TestGpuNativePaletteUploads(ID3D12Device *device)
{
	const auto path = std::filesystem::current_path() /
		(L"gpu-native-palette-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(path);
		ini << "[TextureOverrideBody]\nhash=12345678\ncs_hash=0123456789abcdef\n"
			"match_cs_t0_hash=12345678\ncs_palette_capture_draw=1\ncs_palette_gpu_history=1\ncs_palette_gpu_peer=12345679\n"
			"[TextureOverridePeer]\nhash=12345679\ncs_hash=0123456789abcdef\n"
			"match_cs_t0_hash=12345679\ncs_palette_capture_draw=1\ncs_palette_gpu_history=1\ncs_palette_gpu_peer=12345678\n"
			"[ResourceResult]\ntype=RWBuffer\nformat=R32_UINT\narray=5\ncompute_scope=recording\n";
	}
	Require(DX12ModRuntimeLoad(path.c_str()), "load a GPU-snapshot palette rule");
	std::filesystem::remove(path);
	const auto found = gTextureOverrides.find(0x12345678);
	Require(found != gTextureOverrides.end() && found->second.front().nativePaletteGpuHistory, "parse the GPU history mode");
	const auto &config = found->second.front();
	const auto paired = gTextureOverrides.find(0x12345679);
	Require(paired != gTextureOverrides.end() && paired->second.front().nativePaletteGpuPeerRole == config.hash,
		"parse the reciprocal GPU palette role");
	const auto &peer = paired->second.front();
	DX12ModRefreshRuntimeStateAfterReload();
	DX12ConfigureNativePaletteTracking(true);

	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap GPU palette fixture device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	constexpr UINT paletteBytes = 64;
	constexpr UINT vertexBytes = 40;
	auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto firstUpload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, paletteBytes);
	const auto secondUpload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, paletteBytes);
	const auto nativePalette = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, paletteBytes);
	const auto nativePeerPalette = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, paletteBytes);
	const auto firstVertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexBytes);
	const auto secondVertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexBytes);
	const auto firstPeerVertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexBytes);
	const auto secondPeerVertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexBytes);
	const auto ambiguousPeerVertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexBytes);
	Write(firstUpload.Get(), 17);
	Write(secondUpload.Get(), 41);
	List first(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	List second(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	List draw(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto native = [](const List &recording) {
		return static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	};
	const auto vertexView = [](ID3D12Resource *resource) {
		return D3D12_VERTEX_BUFFER_VIEW{resource->GetGPUVirtualAddress(), vertexBytes, vertexBytes};
	};
	const auto paletteBinding = [](ID3D12Resource *buffer) {
		DX12CurrentComputeUavBinding binding;
		binding.descriptor.kind = "SRV";
		binding.descriptor.structureByteStride = paletteBytes;
		binding.descriptor.viewSize = paletteBytes;
		binding.descriptor.gpuVirtualAddress = buffer->GetGPUVirtualAddress();
		binding.descriptor.resource = DX12WrapperRuntimeUtils::UnwrapResource(buffer);
		return binding;
	};
	const auto input = paletteBinding(nativePalette.Get());
	const auto peerInput = paletteBinding(nativePeerPalette.Get());
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto publish = [&](ID3D12Resource *vertices, const Bunny::TextureOverrideConfig &role,
		const DX12NativeDrawPaletteUpload &snapshot) {
		DX12DescriptorSummary output;
		output.kind = "UAV";
		output.structureByteStride = vertexBytes;
		output.viewSize = vertexBytes;
		output.gpuVirtualAddress = vertices->GetGPUVirtualAddress();
		output.resource = DX12WrapperRuntimeUtils::UnwrapResource(vertices);
		DX12PublishNativeDrawPalette(output, generation, paletteBytes, {}, snapshot, role.hash, role.nativePaletteGpuPeerRole);
	};
	const auto record = [&](List &list, ID3D12Resource *upload, ID3D12Resource *vertices,
		ID3D12Resource *target, const DX12CurrentComputeUavBinding &binding, const Bunny::TextureOverrideConfig &role) {
		std::vector<unsigned char> bytes;
		DX12NativeDrawPaletteUpload snapshot;
		list.list->CopyBufferRegion(target, 0, upload, 0, paletteBytes);
		Require(DX12ObserveNativePalette(native(list), role, binding, bytes, nullptr, &snapshot) &&
			bytes.empty() && snapshot.resource && snapshot.gpuRecording, "upload copied into a GPU-only snapshot");
		Require(snapshot.gpuSlot != nullptr, "preallocated GPU heap supplied the captured slot");
		publish(vertices, role, snapshot);
		return snapshot;
	};
	std::vector<unsigned char> bytes;
	DX12NativeDrawPaletteUpload snapshot;
	Require(!DX12ObserveNativePalette(native(first), config, input, bytes, nullptr, &snapshot),
		"learn the palette target before the upload is recorded");
	Require(!DX12ObserveNativePalette(native(first), peer, peerInput, bytes, nullptr, &snapshot),
		"learn the peer palette target before the upload is recorded");
	const auto previous = record(first, firstUpload.Get(), firstVertices.Get(), nativePalette.Get(), input, config);
	Require(!DX12AcquireNativeDrawPalette(device, vertexView(firstVertices.Get()), &snapshot, false, native(first), true),
		"a producer cannot use an unrelated peer");
	const auto previousPeer = record(first, secondUpload.Get(), firstPeerVertices.Get(), nativePeerPalette.Get(), peerInput, peer);
	Require(!DX12AcquireNativeDrawPalette(device, vertexView(firstVertices.Get()), &snapshot, false, native(draw)),
		"a later draw cannot consume an unsubmitted list's snapshot");
	Require(DX12AcquireNativeDrawPalette(device, vertexView(firstVertices.Get()), &snapshot, false, native(first)),
		"the producer recording may consume its own snapshot");
	Check(first.list->Close());
	first.Submit(queue.Get());

	DX12RuntimeState::IncrementPresentCount(0);
	const auto current = record(second, secondUpload.Get(), secondVertices.Get(), nativePalette.Get(), input, config);
	const auto currentPeer = record(second, firstUpload.Get(), secondPeerVertices.Get(), nativePeerPalette.Get(), peerInput, peer);
	Require(current.resource != previous.resource, "current and previous frames have distinct backing buffers");
	Check(second.list->Close());
	second.Submit(queue.Get());
	DX12CustomComputeSession session;
	Require(DX12CopyCustomComputeNativePalette(device, native(draw), L"ResourceCurrent",
			vertexView(secondVertices.Get()), session, true) &&
		DX12CopyCustomComputeNativePalette(device, native(draw), L"ResourcePrevious",
			vertexView(firstVertices.Get()), session, true, true),
		"bind both GPU snapshots without waiting for the producer queue");
	Require(DX12CopyCustomComputeNativePalette(device, native(draw), L"ResourceCurrentPeer",
			vertexView(secondVertices.Get()), session, true, false, nullptr, true) &&
		DX12CopyCustomComputeNativePalette(device, native(draw), L"ResourcePreviousPeer",
			vertexView(firstVertices.Get()), session, true, true, nullptr, true),
		"current and previous native vertex views select their own recording's peer");
	const auto findSnapshot = [&](const wchar_t *name, const char *message) -> const auto & {
		const auto found = session.snapshots.find(name);
		Require(found != session.snapshots.end(), message);
		return found->second;
	};
	Require(!findSnapshot(L"resourcecurrent", "expected native GPU palette snapshot current").immutableUpload &&
		!findSnapshot(L"resourceprevious", "expected native GPU palette snapshot previous").immutableUpload, "both compute inputs stay in GPU memory");
	Require(DX12CopyCustomComputeNativePalette(device, native(draw), L"ResourceOverwrite",
			vertexView(secondVertices.Get()), session, true) &&
		findSnapshot(L"resourceoverwrite", "expected native GPU palette snapshot overwrite").resource == findSnapshot(L"resourcecurrent", "expected native GPU palette snapshot current").resource,
		"two names initially point to the same palette snapshot");
	Require(DX12CopyCustomComputeBuffer(device, native(draw), L"ResourceOverwrite", L"ResourcePrevious",
			session, nullptr, nullptr, true) &&
		findSnapshot(L"resourceoverwrite", "expected native GPU palette snapshot overwrite").resource != findSnapshot(L"resourcecurrent", "expected native GPU palette snapshot current").resource,
		"overwriting a borrowed snapshot uses a separate copy allocation");

	constexpr char shader[] =
		"struct Bone { uint4 a,b,c,d; };"
		"StructuredBuffer<Bone> cur : register(t0); StructuredBuffer<Bone> prev : register(t1);"
		"StructuredBuffer<Bone> curPeer : register(t2); StructuredBuffer<Bone> prevPeer : register(t3);"
		"StructuredBuffer<Bone> copied : register(t4);"
		"RWBuffer<uint> result : register(u0);"
		"[numthreads(1,1,1)] void main() { result[0]=cur[0].a.x; result[1]=prev[0].a.x;"
		"result[2]=curPeer[0].a.x; result[3]=prevPeer[0].a.x; result[4]=copied[0].a.x; }";
	ComPtr<ID3DBlob> code, layout;
	Check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr));
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &layout, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, layout->GetBufferPointer(), layout->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char empty[] = "[numthreads(1,1,1)] void main() {}";
	ComPtr<ID3DBlob> dummy;
	Check(D3DCompile(empty, sizeof(empty) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &dummy, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {dummy->GetBufferPointer(), dummy->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	draw.list->SetPipelineState(pipeline.Get());
	draw.list->SetComputeRootSignature(root.Get());
	DX12CommandListRuntime::RememberPipelineState(native(draw), DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()));
	DX12CommandListRuntime::RememberComputeRootSignature(native(draw), DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get()));

	auto shaderPath = path;
	shaderPath.replace_extension(L".cso");
	{
		std::ofstream file(shaderPath, std::ios::binary);
		file.write(static_cast<const char *>(code->GetBufferPointer()), code->GetBufferSize());
		Require(file.good(), "write GPU palette consumer fixture");
	}
	Bunny::DX12CustomShaderElementSpec spec;
	spec.section = L"CustomShaderReadGpuPaletteHistory";
	spec.sourceDir = path.parent_path().wstring();
	spec.stageFiles[5] = shaderPath.filename().wstring();
	spec.hasStage[5] = true;
	const DX12DispatchSlotMap bindings{
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0}, DX12ComputeResourceRef::Capture(L"ResourceCurrent")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, DX12ComputeResourceRef::Capture(L"ResourcePrevious")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2}, DX12ComputeResourceRef::Capture(L"ResourceCurrentPeer")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3}, DX12ComputeResourceRef::Capture(L"ResourcePreviousPeer")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4}, DX12ComputeResourceRef::Capture(L"ResourceOverwrite")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0}, DX12ComputeResourceRef::Capture(L"ResourceResult")}};
	const bool ran = DX12RunCustomCompute(device, native(draw), spec, bindings, {1, 1, 1}, session, nullptr);
	std::filesystem::remove(shaderPath);
	Require(ran, "the compute shader reads current and previous palette views directly");
	const auto *result = DX12FindWrittenComputeBuffer(&session, L"ResourceResult");
	std::array<UINT, 5> observed;
	constexpr UINT resultBytes = sizeof(observed);
	Require(result && result->view.byteWidth == resultBytes, "GPU consumer produced all five palette values");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, resultBytes);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {result->view.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	draw.list->ResourceBarrier(1, &barrier);
	draw.list->CopyBufferRegion(readback.Get(), 0, result->view.resource.Get(), 0, resultBytes);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	draw.list->ResourceBarrier(1, &barrier);
	Check(draw.list->Close());
	draw.Submit(queue.Get());
	Drain(device, queue.Get());
	const D3D12_RANGE read{0, resultBytes}, noWrite{};
	void *mapped = nullptr;
	Check(readback->Map(0, &read, &mapped));
	memcpy(observed.data(), mapped, sizeof(observed));
	readback->Unmap(0, &noWrite);
	Require(observed == std::array<UINT, 5>{41, 17, 17, 41, 17},
		"GPU consumption retains distinct current, previous, peer and copied values");
	publish(ambiguousPeerVertices.Get(), peer, currentPeer);
	Require(!DX12AcquireNativeDrawPalette(device, vertexView(secondVertices.Get()), &snapshot, false, native(draw), true),
		"multiple peers in a producer recording fail open instead of selecting the wrong actor");

	List rolling(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	std::unordered_set<ID3D12Resource *> observedSlots;
	bool reused = false;
	for (unsigned i = 0; i < 36; ++i) {
		rolling.list->CopyBufferRegion(nativePalette.Get(), 0, firstUpload.Get(), 0, paletteBytes);
		DX12NativeDrawPaletteUpload transient;
		Require(DX12ObserveNativePalette(native(rolling), config, input, bytes, nullptr, &transient) &&
			transient.gpuSlot, "obtain an idle slot without growing the heap");
		Require(transient.resource != previous.resource && transient.resource != current.resource &&
			transient.resource != previousPeer.resource && transient.resource != currentPeer.resource,
			"producer and consumer recordings keep their older slots pinned");
		reused |= !observedSlots.insert(transient.resource.Get()).second;
		Check(rolling.list->Close());
		rolling.Submit(queue.Get());
		Drain(device, queue.Get());
		Check(rolling.allocator->Reset());
		Check(rolling.list->Reset(rolling.allocator.Get(), nullptr));
	}
	Check(rolling.list->Close());
	Require(reused, "resubmit and reset enough recordings to reuse a previously occupied slot");
	DX12ConfigureNativePaletteTracking(false);
}

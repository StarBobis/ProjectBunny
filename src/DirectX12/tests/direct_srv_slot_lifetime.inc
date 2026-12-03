void TestDirectSrvSlotLifetime(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *object = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &object), "wrap the slot lifetime device");
	wrapped.Attach(static_cast<ID3D12Device *>(object));
	{
		const auto raw = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
		const auto proxy = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT);
		auto *native = DX12WrapperRuntimeUtils::UnwrapResource(proxy.Get());
		Require(native != proxy.Get(), "the barrier batch contains a wrapped resource");
		D3D12_RESOURCE_BARRIER batch[4]{};
		batch[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		batch[0].UAV = {raw.Get()};
		batch[1].Transition = {proxy.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
		batch[2].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
		batch[2].Aliasing = {proxy.Get(), raw.Get()};
		batch[3].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		batch[3].UAV = {proxy.Get()};
		std::vector<D3D12_RESOURCE_BARRIER> storage;
		const D3D12_RESOURCE_BARRIER *unwrapped = nullptr;
		const unsigned previousVariants = DX12RecordingVariants::Mask();
		using Variant = DX12RecordingVariants::Option;
		const unsigned both = static_cast<unsigned>(Variant::BarrierUnwrap);
		const unsigned batchOnly = static_cast<unsigned>(Variant::BarrierBatchProbe);
		const unsigned cacheOnly = static_cast<unsigned>(Variant::WrapperPointerCache);
		Require(DX12RecordingVariants::UseBarrierBatchProbe(batchOnly) &&
			!DX12RecordingVariants::UseWrapperPointerCache(batchOnly) &&
			!DX12RecordingVariants::UseBarrierBatchProbe(cacheOnly) &&
			DX12RecordingVariants::UseWrapperPointerCache(cacheOnly) &&
			DX12RecordingVariants::UseBarrierBatchProbe(both) &&
			DX12RecordingVariants::UseWrapperPointerCache(both), "the measurement modes isolate the barrier batch and pointer cache");
		const unsigned repeat = static_cast<unsigned>(Variant::RepeatRecordingWork);
		for (unsigned mask : {0u, batchOnly, cacheOnly, both, batchOnly | cacheOnly, repeat, 0u}) {
			DX12RecordingVariants::Set(mask);
			Require(DX12RecordingVariants::ModVisibleMask() == (mask & both), "only existing variant bits are visible to the mod");
			DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(batch, 1, &storage, &unwrapped);
			Require(unwrapped == batch, "a native barrier keeps its original storage");
			DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(batch, 4, &storage, &unwrapped);
			Require(unwrapped == storage.data() && unwrapped[0].UAV.pResource == raw.Get() &&
				unwrapped[1].Transition.pResource == native && unwrapped[2].Aliasing.pResourceBefore == native &&
				unwrapped[2].Aliasing.pResourceAfter == raw.Get() && unwrapped[3].UAV.pResource == native &&
				batch[1].Transition.pResource == proxy.Get(), "unwrap every pointer while preserving the original barrier array");
			DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(batch + 2, 1, &storage, &unwrapped);
			Require(unwrapped == storage.data() && unwrapped[0].Aliasing.pResourceBefore == native &&
				unwrapped[0].Aliasing.pResourceAfter == raw.Get(), "unwrap aliasing when it is the first changed barrier");
			DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(batch + 3, 1, &storage, &unwrapped);
			Require(unwrapped == storage.data() && unwrapped[0].UAV.pResource == native,
				"unwrap UAV when it is the first changed barrier");
		}
		DX12RecordingVariants::Set(previousVariants);
	}

	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{heapType, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> visible;
	Check(device->CreateDescriptorHeap(&visibleDesc, IID_PPV_ARGS(&visible)));
	const UINT logicalSize = 1;
	Check(visible->SetPrivateData(DX12DirectDraw::LogicalHeapCount, sizeof(logicalSize), &logicalSize));

	const auto makePatch = [&](UINT value) {
		auto buffer = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(value));
		const D3D12_RANGE noRead{};
		void *data = nullptr;
		Check(buffer->Map(0, &noRead, &data));
		std::memcpy(data, &value, sizeof(value));
		buffer->Unmap(0, nullptr);
		const D3D12_DESCRIPTOR_HEAP_DESC storageDesc{heapType, 1};
		ComPtr<ID3D12DescriptorHeap> storage;
		Check(device->CreateDescriptorHeap(&storageDesc, IID_PPV_ARGS(&storage)));
		D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
		desc.Format = DXGI_FORMAT_R32_UINT;
		desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.Buffer.NumElements = 1;
		DX12ModIaReplacement::DrawSrvTablePatch patch;
		patch.textureView = std::make_shared<const DX12TextureView>(device, buffer.Get(), desc, storage.Get(), 0);
		patch.replacementCpu = patch.textureView->cpu;
		device->CreateShaderResourceView(buffer.Get(), &desc, patch.replacementCpu);
		return patch;
	};
	const auto firstPatch = makePatch(123);
	{
		auto patch = firstPatch;
		patch.layoutOnlyStage = D3D12_SHADER_VISIBILITY_PIXEL;
		patch.binding.tableHeap = visible.Get();
		patch.binding.tableGpuStart = visible->GetGPUDescriptorHandleForHeapStart();
		std::shared_ptr<DX12DirectDrawPatchList> patches;
		DX12AuditStoreDirectDrawPatch(patches, patch);
		const auto pinned = patches;
		DX12AuditStoreDirectDrawPatch(patches, patch);
		Require(patches == pinned && patches->size() == 1, "retain a pinned snapshot across an identical assignment");
		patch.binding.tableGpuStart.ptr += device->GetDescriptorHandleIncrementSize(heapType);
		DX12AuditStoreDirectDrawPatch(patches, patch);
		Require(patches != pinned && patches->size() == 1 &&
			patches->front().binding.tableGpuStart.ptr == patch.binding.tableGpuStart.ptr &&
			pinned->front().binding.tableGpuStart.ptr != patch.binding.tableGpuStart.ptr,
			"publish a fresh snapshot when the live table changes");
		const auto previousView = patches;
		const auto newView = makePatch(456);
		patch.textureView = newView.textureView;
		patch.replacementCpu = newView.replacementCpu;
		DX12AuditStoreDirectDrawPatch(patches, patch);
		Require(patches != previousView && patches->front().textureView == newView.textureView &&
			previousView->front().textureView == firstPatch.textureView, "preserve earlier draws when a texture view changes");
	}
	const auto secondPatch = makePatch(456);

	const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
	D3D12_ROOT_PARAMETER rootParams[2]{};
	rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParams[0].DescriptorTable = {1, &range};
	rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{2, rootParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
	ComPtr<ID3DBlob> rootBytes, shader;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBytes, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char source[] =
		"Buffer<uint> input:register(t0); RWByteAddressBuffer output:register(u0);"
		"[numthreads(1,1,1)]void main(){output.Store(0,input[0]);}";
	Check(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	const D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{root.Get(), {shader->GetBufferPointer(), shader->GetBufferSize()}};
	ComPtr<ID3D12PipelineState> pso;
	Check(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)));
	D3D12_HEAP_PROPERTIES outputHeap{D3D12_HEAP_TYPE_DEFAULT};
	D3D12_RESOURCE_DESC outputDesc{};
	outputDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	outputDesc.Width = sizeof(UINT);
	outputDesc.Height = outputDesc.DepthOrArraySize = outputDesc.MipLevels = outputDesc.SampleDesc.Count = 1;
	outputDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> output;
	Check(device->CreateCommittedResource(&outputHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto native = [](const List &recording) {
		return static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	};
	const auto resolve = [&](const List &recording, const auto &patch, D3D12_GPU_DESCRIPTOR_HANDLE &handle) {
		return DX12AuditResolveDirectSrvSlot(device, native(recording), visible.Get(), patch, handle);
	};
	const auto record = [&](const List &recording, D3D12_GPU_DESCRIPTOR_HANDLE handle) {
		auto *list = native(recording);
		auto *heap = visible.Get();
		list->SetPipelineState(pso.Get());
		list->SetComputeRootSignature(root.Get());
		list->SetDescriptorHeaps(1, &heap);
		list->SetComputeRootDescriptorTable(0, handle);
		list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
		list->Dispatch(1, 1, 1);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	};
	const auto checkOutput = [&](const List &recording, UINT wanted) {
		auto *list = static_cast<ID3D12CommandList *>(native(recording));
		queue->ExecuteCommandLists(1, &list);
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, sizeof(UINT)}, noWrites{};
		void *data = nullptr;
		Check(readback->Map(0, &range, &data));
		const UINT value = *static_cast<const UINT *>(data);
		readback->Unmap(0, &noWrites);
		Require(value == wanted, "the retained or reused descriptor addresses the intended GPU resource");
	};

	List first(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	D3D12_GPU_DESCRIPTOR_HANDLE firstHandle{};
	Require(resolve(first, firstPatch, firstHandle), "reserve the single slot");
	auto *firstRuntime = DX12CommandListRuntime::GetStatePtrFast(native(first));
	Require(firstRuntime && firstRuntime->recordingPipelines, "lease attached to the allocator");
	record(first, firstHandle);
	Check(first.list->Close());
	checkOutput(first, 123);

	List scratch(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto poolFirst = DX12AuditAcquireRecordedStreamBuffer(device, native(scratch), 64);
	const auto poolSecond = DX12AuditAcquireRecordedStreamBuffer(device, native(scratch), 96);
	Require(poolFirst && poolSecond && poolFirst != poolSecond, "replayable stream captures have separate storage");
	D3D12_GPU_DESCRIPTOR_HANDLE handle{};
	Require(resolve(scratch, firstPatch, handle) && handle.ptr == firstHandle.ptr, "reuse an identical live view");
	Require(!resolve(scratch, secondPatch, handle), "a submitted but replayable recording blocks slot overwrite");
	Check(scratch.list->Close());
	checkOutput(first, 123);
	Check(first.allocator->Reset());
	Check(scratch.allocator->Reset());
	Check(scratch.list->Reset(scratch.allocator.Get(), nullptr));
	const auto poolReused = DX12AuditAcquireRecordedStreamBuffer(device, native(scratch), 128);
	Require(poolReused == poolFirst && poolReused->GetDesc().Width >= 128,
		"the completed allocator can reuse a stream buffer for a different capture size");
	{
		List budget(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		constexpr UINT64 oneMiB = 1024 * 1024;
		for (int i = 0; i < 6; ++i)
			Require(DX12AuditAcquireRecordedStreamBuffer(device, native(budget), oneMiB) != nullptr,
				"stream captures use the bounded additional allocator budget");
		Require(DX12AcquireRecordedComputeBuffer(device, native(budget), oneMiB) == nullptr,
			"additional stream capacity cannot be claimed by compute buffers");
		Require(DX12AuditAcquireRecordedStreamBuffer(device, native(budget), oneMiB) == nullptr,
			"an allocator cannot grow past its combined stream budget");
		Check(budget.list->Close());
	}
	{
		List compute(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		constexpr UINT64 largeBytes = 8 * 1024 * 1024;
		const auto current = DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes);
		const auto previous = DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes);
		Require(current && previous && current != previous && current->GetDesc().Width == largeBytes &&
			previous->GetDesc().Width == largeBytes, "large compute streams keep distinct exact-width storage");
		Check(compute.list->Close());
		Check(compute.list->Reset(compute.allocator.Get(), nullptr));
		const auto otherRecording = DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes);
		Require(otherRecording && otherRecording != current && otherRecording != previous,
			"Resetting a list alone leaves large buffers leased to its allocator");
		Check(compute.list->Close());
		Check(compute.allocator->Reset());
		Check(compute.list->Reset(compute.allocator.Get(), nullptr));
		Require(DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes) == current &&
			DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes) == previous,
			"a completed allocator can reuse both large compute buffers");
		Check(compute.list->Close());
		for (unsigned i = 0; i <= 6; ++i)
			Check(compute.allocator->Reset());
		Check(compute.list->Reset(compute.allocator.Get(), nullptr));
		const auto fresh = DX12AcquireRecordedComputeBuffer(device, native(compute), largeBytes);
		Require(fresh && fresh != current && fresh != previous && fresh != otherRecording,
			"unused large buffers leave the pool on allocator reset");
		Check(compute.list->Close());
	}
	{
		List arguments(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		constexpr UINT64 pageBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		const auto stream = DX12AuditAcquireRecordedStreamBuffer(device, native(arguments), pageBytes);
		const auto firstPage = DX12AcquireRecordedDrawArgumentPage(device, native(arguments));
		Require(stream && firstPage && stream != firstPage,
			"argument and stream pages with different starting states remain separate");
		Check(arguments.list->Close());
		Check(arguments.list->Reset(arguments.allocator.Get(), nullptr));
		const auto secondPage = DX12AcquireRecordedDrawArgumentPage(device, native(arguments));
		Require(secondPage && firstPage != secondPage, "an earlier recording keeps its argument page before allocator reset");
		Check(arguments.list->Close());
		Check(arguments.allocator->Reset());
		Check(arguments.list->Reset(arguments.allocator.Get(), nullptr));
		Require(DX12AcquireRecordedDrawArgumentPage(device, native(arguments)) == firstPage,
			"the completed allocator can reopen the same argument page");
		Check(arguments.list->Close());
	}
	Require(resolve(scratch, secondPatch, handle) && handle.ptr == firstHandle.ptr, "both allocator resets release the slot");
	record(scratch, handle);
	Check(scratch.list->Close());
	checkOutput(scratch, 456);

	for (UINT generation = 0; generation < 96; ++generation) {
		Check(scratch.allocator->Reset());
		Check(scratch.list->Reset(scratch.allocator.Get(), nullptr));
		const auto fresh = makePatch(generation);
		Require(resolve(scratch, fresh, handle) && handle.ptr == firstHandle.ptr,
			"successive replacements do not exhaust the fixed shader-visible heap");
		Check(scratch.list->Close());
	}
}

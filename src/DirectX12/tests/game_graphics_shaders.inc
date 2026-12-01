// An ordinary game command list renders a one-row offscreen target. Its own root
// constants, viewport and scissor stay bound across both injected stages.
void TestGameGraphicsShaders(ID3D12Device *device, ID3D12CommandQueue *queue,
	ID3D12CommandQueue *wrappedQueue, IDXGISwapChain *chain)
{
	using Vm = MigotoCommandVmUtils;
	ComPtr<ID3D12Device> wrapped = device;
	void *ptr = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap game graphics device");
	wrapped.Attach(static_cast<ID3D12Device *>(ptr));
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameter.Constants.Num32BitValues = 2;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	const std::string constants = "cbuffer Args:register(b0){uint hide;uint green;};";
	const std::string shape = "float4 main(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	const auto vsText = constants + "float4 main(uint i:SV_VertexID):SV_Position{if(hide)return float4(-1,-1,0,1);"
		"return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	const auto psText = constants + "float4 main():SV_Target{return float4(0,green,0,1);}";
	ComPtr<ID3DBlob> vs, ps;
	Check(D3DCompile(vsText.data(), vsText.size(), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
	Check(D3DCompile(psText.data(), psText.size(), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, vs.Get(), ps.Get(), &desc);
	desc.pRootSignature = root.Get();
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	const auto dir = std::filesystem::current_path() / (L"game-shaders-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	Require(std::filesystem::create_directory(dir), "create game shader fixture");
	std::ofstream(dir / "custom-vs.hlsl") << shape;
	std::ofstream(dir / "pre.hlsl") << "float4 main():SV_Target{return float4(1,0,0,1);}";
	const auto setPost = [&](bool reloaded) {
		std::ofstream(dir / "post.hlsl") << constants << (reloaded ?
			"float4 main():SV_Target{return float4(green,green,0,1);}" :
			"float4 main():SV_Target{return float4(0,0,green,1);}");
	};
	setPost(false);
	std::ostringstream config;
	config << "global $pre=0\nglobal $post=0\nglobal $indexed=0\nglobal $missing=0\nglobal $hit=0\nglobal $wrong=0\n"
		"[PresetPair]\nunique_triggers_required=2\n$hit=7\n[PresetWrong]\n$wrong=8\n"
		"[ShaderOverrideGame]\nhash=" << std::hex << DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)
		<< "\nrun=CustomShaderPre\npost run=CustomShaderPost\nrun=CustomShaderIndexed\nrun=CustomShaderMissing\n"
		"[CustomShaderPre]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\nif $pre\npreset=Pair\ndraw=3,0\nendif\n"
		"[CustomShaderPost]\nvs=custom-vs.hlsl\nps=post.hlsl\ncull=none\nif $post\npost preset=Pair\ndraw=3,0\nendif\n"
		"[CustomShaderIndexed]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\nif $indexed\ndrawindexed=3,0,0\nendif\n"
		"[CustomShaderMissing]\nvs=custom-vs.hlsl\nps=missing-ps.hlsl\nif $missing\npreset=Wrong\ndraw=3,0\nendif\n";
	const auto ini = dir / "main.ini";
	LoadPresentFixture(ini, config.str());
	constexpr UINT width = 6;
	D3D12_HEAP_PROPERTIES heaps{};
	heaps.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC surface{};
	surface.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	surface.Width = width;
	surface.Height = surface.DepthOrArraySize = surface.MipLevels = surface.SampleDesc.Count = 1;
	surface.Format = desc.RTVFormats[0];
	surface.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> target;
	const D3D12_CLEAR_VALUE clearValue{surface.Format, {0, 0, 0, 0}};
	Check(device->CreateCommittedResource(&heaps, D3D12_HEAP_FLAG_NONE, &surface, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue, IID_PPV_ARGS(&target)));
	const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	Check(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)));
	const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	const auto indices = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 3 * sizeof(UINT));
	const std::array<UINT, 3> words{0, 1, 2};
	void *mapped = nullptr;
	Check(indices->Map(0, nullptr, &mapped));
	memcpy(mapped, words.data(), sizeof(words));
	indices->Unmap(0, nullptr);
	const D3D12_INDEX_BUFFER_VIEW ib{indices->GetGPUVirtualAddress(), sizeof(words), DXGI_FORMAT_R32_UINT};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	const auto record = [&](List &game) {
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		list->SetPipelineState(pipeline.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		const float clear[4]{};
		list->ClearRenderTargetView(rtv, clear, 0, nullptr);
		const D3D12_VIEWPORT viewport{0,0,width,1,0,1};
		list->RSSetViewports(1, &viewport);
		const auto pixel = [&](LONG x, UINT hide, bool pre, bool post, bool indexed) {
			const D3D12_RECT clip{x,0,x+1,1};
			list->RSSetScissorRects(1, &clip);
			const UINT data[]{hide,1};
			list->SetGraphicsRoot32BitConstants(0, 2, data, 0);
			Vm::SetGlobal(L"$pre", pre);
			Vm::SetGlobal(L"$post", post);
			Vm::SetGlobal(L"$indexed", indexed);
			Vm::SetGlobal(L"$missing", x == 4);
			if (x == 3)
				native->DrawInstanced(3, 1, 0, 0); // Follow the post draw without re-binding the game's PSO.
			else
				list->DrawInstanced(3, 1, 0, 0);
		};
		pixel(0, 1, true, false, false);
		pixel(1, 0, true, false, false);
		pixel(2, 0, true, true, false);
		pixel(3, 0, false, false, false);
		pixel(4, 0, false, false, false);
		pixel(5, 1, false, false, true);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		dst.PlacedFootprint.Footprint = {surface.Format, width, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
		Check(list->Close());
	};
	const auto submit = [&](List &game, UINT postColor) {
		ID3D12CommandList *batch[]{game.list.Get()};
		wrappedQueue->ExecuteCommandLists(1, batch);
		Drain(device, queue);
		const D3D12_RANGE read{0, width * sizeof(UINT)}, none{};
		Check(readback->Map(0, &read, &mapped));
		std::array<UINT, width> pixels;
		std::memcpy(pixels.data(), mapped, sizeof(pixels));
		readback->Unmap(0, &none);
		std::printf("Game shader offscreen pixels:");
		for (UINT pixel : pixels)
			std::printf(" %08x", pixel);
		std::printf("\n");
		Require(pixels == std::array<UINT,width>{0xff0000ff, 0xff00ff00, postColor, 0xff00ff00, 0xff00ff00, 0xff0000ff},
			"custom stages respect the game target, pre/post order, original PSO and indexed bindings");
	};
	Vm::State vm;
	List discarded(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(discarded);
	Check(discarded.list->Reset(discarded.allocator.Get(), nullptr));
	Check(discarded.list->Close());
	ID3D12CommandList *emptyBatch[]{discarded.list.Get()};
	wrappedQueue->ExecuteCommandLists(1, emptyBatch);
	Drain(device, queue);
	List old(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(old);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 0 && vm.Evaluate(L"$wrong") == 0, "recording alone cannot trigger an unsubmitted game shader");
	submit(old, 0xffff0000);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 7 && vm.Evaluate(L"$wrong") == 0, "two submitted independent shaders trigger only the admitted preset");
	setPost(true);
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "reload game graphics shaders via F10");
	DX12HotPathState::Update();
	submit(old, 0xffff0000);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 0, "the previous recording retains its PSO and cannot signal the reloaded preset");
	List fresh(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(fresh);
	submit(fresh, 0xff00ffff);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 7 && vm.Evaluate(L"$wrong") == 0, "newly recorded work uses the reloaded graphics and signals");
	Drain(device, queue); // Present can queue a flip after the last draw fence.
	LoadPresentFixture(ini, "");
	for (const auto *name : {L"main.ini", L"custom-vs.hlsl", L"pre.hlsl", L"post.hlsl"})
		std::filesystem::remove(dir / name);
	std::filesystem::remove(dir);
}

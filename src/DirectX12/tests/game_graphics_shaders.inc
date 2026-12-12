#include "game_line_rasterization.inc"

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
	rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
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
	const auto writeLocalIndices = [&](bool degenerate) {
		const std::array<UINT16, 3> words{0, static_cast<UINT16>(degenerate ? 0 : 1), static_cast<UINT16>(degenerate ? 0 : 2)};
		std::ofstream(dir / "visible.ib", std::ios::binary).write(reinterpret_cast<const char *>(words.data()), sizeof(words));
	};
	writeLocalIndices(false);
	const std::array<UINT, 4> degenerate{};
	std::ofstream(dir / "degenerate.ib", std::ios::binary).write(reinterpret_cast<const char *>(degenerate.data()), sizeof(degenerate));
	std::ostringstream config;
	config << "global $pre=0\nglobal $post=0\nglobal $indexed=0\nglobal $missing=0\nglobal $hit=0\nglobal $wrong=0\nglobal $localib=0\n"
		"[PresetPair]\nunique_triggers_required=2\n$hit=7\n[PresetWrong]\n$wrong=8\n"
		"[ShaderOverrideGame]\nhash=" << std::hex << DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)
		<< "\nrun=CustomShaderPre\npost run=CustomShaderPost\nrun=CustomShaderIndexed\nrun=CustomShaderMissing\npost run=CustomShaderLocalIb\n"
		"[ResourceVisible]\nformat=R16_UINT\nfilename=visible.ib\n[ResourceDegenerate]\nformat=R32_UINT\nfilename=degenerate.ib\n"
		"[CustomShaderLocalIb]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\n"
		"if $localib == 1\nib=ref ResourceVisible\ndrawindexed=3,0,0\nib=ResourceDegenerate\ndrawindexed=3,0,0\nendif\n"
		"if $localib == 2\nib=ResourceVisible\ndrawindexed=3,1,0\nib=null\ndrawindexed=3,1,0\nib=ResourceMissingIb\ndrawindexed=3,1,0\nendif\n"
		"[CustomShaderPre]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\n"
		"if $pre && scissor0_right == scissor_left + 1 && scissor_top == 0 && scissor0_bottom == 1\n"
		"if (scissor_left == 0 && scissor1_left == 6 && scissor1_right == 9) || (scissor_left > 0 && scissor1_bottom == 0)\n"
		"preset=Pair\ndraw=3,0\nendif\nendif\n"
		"[CustomShaderPost]\nvs=custom-vs.hlsl\nps=post.hlsl\ncull=none\n"
		"if $post && scissor_right == 3 && scissor15_right == 0\npost preset=Pair\ndraw=3,0\nendif\n"
		"[CustomShaderIndexed]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\ntopology=triangle_strip\nif $indexed\ndrawindexed=4,0,0\nendif\n"
		"[CustomShaderMissing]\nvs=custom-vs.hlsl\nps=missing-ps.hlsl\nif $missing\npreset=Wrong\ndraw=3,0\nendif\n";
	const auto ini = dir / "main.ini";
	LoadPresentFixture(ini, config.str());
	constexpr UINT width = 9;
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
	const std::array<UINT, 4> words{0, 0, 1, 2};
	const auto indices = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(words));
	void *mapped = nullptr;
	Check(indices->Map(0, nullptr, &mapped));
	memcpy(mapped, words.data(), sizeof(words));
	indices->Unmap(0, nullptr);
	const D3D12_INDEX_BUFFER_VIEW ib{indices->GetGPUVirtualAddress(), sizeof(words), DXGI_FORMAT_R32_UINT};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	const auto begin = [&](ID3D12GraphicsCommandList *list, ID3D12PipelineState *pso) {
		list->SetPipelineState(pso);
		list->SetGraphicsRootSignature(root.Get());
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		const float clear[4]{};
		list->ClearRenderTargetView(rtv, clear, 0, nullptr);
	};
	const auto record = [&](List &game) {
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, pipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		const D3D12_VIEWPORT viewports[] = {{0,0,width,1,0,1}, {6,0,3,1,0,1}};
		list->RSSetViewports(2, viewports);
		const auto pixel = [&](LONG x, UINT hide, bool pre, bool post, bool indexed) {
			const D3D12_RECT clip[] = {{x,0,x+1,1}, {6,0,9,1}};
			if (x == 1)
				list->RSSetViewports(1, viewports);
			list->RSSetScissorRects(x == 0 ? 2 : 1, clip);
			const UINT data[]{hide,1};
			list->SetGraphicsRoot32BitConstants(0, 2, data, 0);
			Vm::SetGlobal(L"$pre", pre);
			Vm::SetGlobal(L"$post", post);
			Vm::SetGlobal(L"$indexed", indexed);
			Vm::SetGlobal(L"$missing", x == 4);
			Vm::SetGlobal(L"$localib", x == 6 ? 1 : x == 7 ? 2 : 0);
			if (x == 8)
				native->DrawIndexedInstanced(3, 1, 1, 0, 0); // Game IB restored after scoped draws and failed bindings.
			else if (x == 3)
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
		pixel(6, 1, false, false, false);
		pixel(7, 1, false, false, false);
		pixel(8, 0, false, false, false);
	};
	const auto finish = [&](List &game) {
		auto *list = game.list.Get();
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
	const auto submit = [&](List &game) {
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
		return pixels;
	};
	const auto checkColors = [&](List &game, UINT postColor, UINT indexedColor) {
		Require(submit(game) == std::array<UINT,width>{0xff0000ff, 0xff00ff00, postColor, 0xff00ff00, 0xff00ff00, 0xff0000ff,
			indexedColor, 0, 0xff00ff00},
			"custom stages respect the game target, pre/post order, original PSO and indexed bindings");
	};
	Vm::State vm;
	List discarded(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(discarded);
	finish(discarded);
	Check(discarded.list->Reset(discarded.allocator.Get(), nullptr));
	auto *nativeDiscarded = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(discarded.list.Get()));
	const auto readRight = [&] { return DX12CommandListExecutor::ReadGameScissor(nativeDiscarded, 0, ParamOverrideType::SCISSOR_RIGHT); };
	Require(readRight() == 0, "Reset clears the previous recording's scissor rectangles");
	const D3D12_RECT discardedClip{1, 0, 5, 1};
	discarded.list->RSSetScissorRects(1, &discardedClip);
	Require(readRight() == 5, "a recording can bind a new rectangle after Reset");
	discarded.list->ClearState(nullptr);
	Require(readRight() == 0, "ClearState restores the empty rasterizer state");
	Check(discarded.list->Close());
	ID3D12CommandList *emptyBatch[]{discarded.list.Get()};
	wrappedQueue->ExecuteCommandLists(1, emptyBatch);
	Drain(device, queue);
	List old(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(old);
	finish(old);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 0 && vm.Evaluate(L"$wrong") == 0, "recording alone cannot trigger an unsubmitted game shader");
	checkColors(old, 0xffff0000, 0xff0000ff);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 7 && vm.Evaluate(L"$wrong") == 0, "two submitted independent shaders trigger only the admitted preset");
	setPost(true);
	writeLocalIndices(true);
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, ini.c_str()), "reload game graphics shaders via F10");
	DX12HotPathState::Update();
	checkColors(old, 0xffff0000, 0xff0000ff);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 0, "the previous recording retains its PSO and cannot signal the reloaded preset");
	List fresh(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	record(fresh);
	finish(fresh);
	checkColors(fresh, 0xff00ffff, 0);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hit") == 7 && vm.Evaluate(L"$wrong") == 0, "newly recorded work uses the reloaded graphics and signals");
	Drain(device, queue); // Present can queue a flip after the last draw fence.
	// Only topology requires resident IA state in this configuration (no indexed draw).
	std::ostringstream topologyConfig;
	topologyConfig << "global $x=0\n[ShaderOverrideTopology]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)
		<< "\nrun=CustomShaderLine\npost run=CustomShaderPoint\nrun=CustomShaderStrip\n"
		"post run=CustomShaderPatch\npost run=CustomShaderInvalid\n"
		"[CustomShaderLine]\nvs=line.hlsl\nps=pre.hlsl\ntopology=line_strip\nif $x == 1\ndraw=3,0\nendif\n"
		"[CustomShaderPoint]\nvs=point.hlsl\nps=post.hlsl\ntopology=point_list\nif $x == 0 || $x == 2 || $x >= 6\npost draw=1,0\nendif\n"
		"[CustomShaderStrip]\nvs=strip.hlsl\nps=pre.hlsl\ntopology=triangle_strip\nif $x == 5\ndraw=4,0\nendif\n"
		"[CustomShaderPatch]\nvs=custom-vs.hlsl\nps=pre.hlsl\ntopology=3_control_point_patch_list\nif $x == 4\ndraw=3,0\nendif\n"
		"[CustomShaderInvalid]\nvs=custom-vs.hlsl\nps=pre.hlsl\ntopology=999999999999_control_point_patch_list\nif $x == 4\ndraw=3,0\nendif\n";
	std::ofstream(dir / "line.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{return float4(i==2?1:-1,0,0,1);}";
	std::ofstream(dir / "point.hlsl") << "float4 main():SV_Position{return float4(0,0,0,1);}";
	std::ofstream(dir / "strip.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{return float4(i==2?3:-1,i==3?3:-1,0,1);}";
	LoadPresentFixture(ini, topologyConfig.str());
	dx12stream::Layout layout(nullptr);
	std::vector<std::byte> stream;
	layout.Write(stream, dx12stream::Root, root.Get(), true);
	layout.Write(stream, dx12stream::VS, desc.VS, true);
	layout.Write(stream, dx12stream::PS, desc.PS, true);
	layout.Write(stream, dx12stream::Topology, desc.PrimitiveTopologyType, true);
	layout.Write(stream, dx12stream::Raster, desc.RasterizerState, true);
	layout.Write(stream, dx12stream::Targets, D3D12_RT_FORMAT_ARRAY{{surface.Format}, 1}, true);
	const D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{stream.size(), stream.data()};
	ComPtr<ID3D12Device2> device2;
	Check(wrapped.As(&device2));
	ComPtr<ID3D12PipelineState> streamPipeline;
	Check(device2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(&streamPipeline)));
	for (auto *gamePipeline : {pipeline.Get(), streamPipeline.Get()}) {
		List bundle(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_BUNDLE);
		bundle.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		Check(bundle.list->Close());
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		if (gamePipeline == streamPipeline.Get()) {
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			LoadPresentFixture(ini, topologyConfig.str(), DX12ModLoadReason::UserReload);
		}
		begin(list, gamePipeline);
		native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			if (x == 1)
				list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			if (x == 6) {
				// The bundle leaves a strip on the GPU. Rebinding the game's
				// pipeline and arguments cannot recover the parent's IA topology.
				list->ExecuteBundle(bundle.list.Get());
				Require(DX12CommandListExecutor::ReadGameScissor(native, 0, ParamOverrideType::SCISSOR_RIGHT) == x,
					"the parent's scissor does not change when executing a bundle");
				list->SetPipelineState(gamePipeline);
				list->SetGraphicsRootSignature(root.Get());
				list->IASetIndexBuffer(&ib);
			}
			if (x == 7)
				list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
			const D3D12_RECT clip{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &clip);
			list->RSSetViewports(1, &viewport);
			const UINT data[]{x == 1 || x == 5, 1};
			list->SetGraphicsRoot32BitConstants(0, 2, data, 0);
			Vm::SetGlobal(L"$x", x);
			if (x >= 6)
				(x == 8 ? native : list)->DrawIndexedInstanced(4, 1, 0, 0, 0);
			else
				(x == 3 ? native : list)->DrawInstanced(3, 1, 0, 0);
		}
		finish(game);
		std::printf("Explicit topology with %s PSO. ", gamePipeline == pipeline.Get() ? "traditional" : "stream");
		Require(submit(game) == std::array<UINT,width>{0xff00ff00,0xff0000ff,0xff00ffff,0xff00ff00,0xff00ff00,0xff0000ff,
			0xff00ff00,0xff00ffff,0xff00ff00}, "explicit topology, bundle invalidation, rebinding and native game restoration");
	}
	std::ofstream(dir / "outside-vs.hlsl") <<
		"float4 main(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,-1,1);}";
	const char *clipSettings[] = {"depth_clip_enable=OFF\n", "depth_clip_enable=$clip == 1\n", "",
		"depth_clip_enable=invalid\ndepth_clip_enable=0\n", "depth_clip_enable=$clip == 0\n",
		"depth_clip_enable=\ndepth_clip_enable=ON\ndepth_clip_enable=0\n", "depth_clip_enable=0\n"};
	std::ostringstream clipConfig;
	clipConfig << "global $x=0\nglobal $clip=1\n[ShaderOverrideDepthClip]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength) << '\n';
	for (size_t i = 0; i < std::size(clipSettings); ++i)
		clipConfig << "post run=CustomShaderClip" << i << '\n';
	for (size_t i = 0; i < std::size(clipSettings); ++i)
		clipConfig << "[CustomShaderClip" << i << "]\nvs=outside-vs.hlsl\nps=pre.hlsl\ncull=none\n"
			<< clipSettings[i] << "if $x == " << i << "\npost draw=3,0\nendif\n";
	LoadPresentFixture(ini, clipConfig.str(), DX12ModLoadReason::UserReload);
	Vm::SetGlobal(L"$clip", 0); // The PSO uses the value evaluated at load.
	auto unclippedRaster = desc.RasterizerState;
	unclippedRaster.DepthClipEnable = FALSE;
	auto unclippedStream = stream;
	dx12stream::Layout(&streamDesc).Write(unclippedStream, dx12stream::Raster, unclippedRaster);
	const D3D12_PIPELINE_STATE_STREAM_DESC unclippedDesc{unclippedStream.size(), unclippedStream.data()};
	ComPtr<ID3D12PipelineState> unclippedPipeline;
	Check(device2->CreatePipelineState(&unclippedDesc, IID_PPV_ARGS(&unclippedPipeline)));
	for (auto *source : {pipeline.Get(), unclippedPipeline.Get()}) {
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, source);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			const D3D12_RECT rect{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &rect);
			list->RSSetViewports(1, &viewport);
			const UINT arguments[]{x != 7, 1};
			list->SetGraphicsRoot32BitConstants(0, 2, arguments, 0);
			Vm::SetGlobal(L"$x", x);
			(x == 7 ? native : list)->DrawInstanced(3, 1, 0, 0);
		}
		finish(game);
		const UINT red = 0xff0000ff, inherited = source == pipeline.Get() ? 0 : red;
		Require(submit(game) == std::array<UINT,width>{red,0,inherited,inherited,red,0,red,0xff00ff00,0},
			"depth clipping honors aliases, load-time expressions, first nonempty values, inheritance and game PSO restoration");
	}
	std::ofstream(dir / "green.hlsl") << "float4 main():SV_Target{return float4(0,1,0,1);}";
	const std::string presentClip = "[Present]\npost run=CustomShaderBackground\npost run=CustomShaderOutside\n"
		"[CustomShaderBackground]\nvs=custom-vs.hlsl\nps=green.hlsl\ncull=none\ndraw=3,0\n"
		"[CustomShaderOutside]\nvs=outside-vs.hlsl\nps=pre.hlsl\ncull=none\ndraw=3,0\n";
	ComPtr<IDXGISwapChain3> clipChain;
	Check(chain->QueryInterface(IID_PPV_ARGS(&clipChain)));
	const auto rasterEnums = [&](const char *settings, D3D12_FILL_MODE fill, D3D12_CULL_MODE cull, BOOL ccw) {
		LoadPresentFixture(ini, std::string("[Present]\npost run=CustomShaderBackground\npost run=CustomShaderShape\n"
			"[CustomShaderBackground]\nvs=custom-vs.hlsl\nps=green.hlsl\ncull=none\ndraw=3,0\n"
			"[CustomShaderShape]\nvs=custom-vs.hlsl\nps=pre.hlsl\ndraw=3,0\n") + settings, DX12ModLoadReason::UserReload);
		const auto elements = gCustomShaderElementSnapshot.load();
		const auto entry = std::find_if(elements->begin(), elements->end(), [](const auto &item) {
			return !_wcsicmp(item.first.c_str(), L"CustomShaderShape");
		});
		Require(entry != elements->end(), "loaded Present rasterizer enum fixture");
		D3D12_RASTERIZER_DESC raster{};
		Bunny::DX12CustomShaderPipelineAssembler::FillRasterizerDesc(entry->second, &raster);
		Require(raster.FillMode == fill && raster.CullMode == cull && raster.FrontCounterClockwise == ccw,
			"rasterizer enums use the first nonempty declaration and accept DX11 names");
		Check(chain->Present(0, 0));
		return ReadPresentPixels(device, queue, clipChain.Get());
	};
	Require(rasterEnums("fill=\nfill=d3d11_FILL_wireframe\nfill=solid\ncull=D3D11_CULL_NONE\ncull=back\n"
		"front=CounterClockwise\nfront=Clockwise\n", D3D12_FILL_MODE_WIREFRAME, D3D12_CULL_MODE_NONE, TRUE)
		== std::array<UINT,2>{0xff00ff00, 0xff00ff00}, "wireframe leaves both interior pixels green");
	Require(rasterEnums("fill=D3D11_FILL_SOLID\ncull=none\nfront=Clockwise\n", D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE)
		== std::array<UINT,2>{0xff0000ff, 0xff0000ff}, "reloading solid fill covers both pixels in red");
	const auto rasterDefaults = rasterEnums("", D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE);
	Require(rasterEnums("fill=unknown\nfill=wireframe\ncull=D3D11_CULL_INVALID\ncull=none\nfront=unknown\nfront=CounterClockwise\n",
		D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE) == rasterDefaults, "invalid first enums retain Present defaults");
	for (const auto &[setting, color] : std::array<std::pair<const char *, UINT>, 4>{{
		{"depth_clip_enable=off\n", 0xff0000ff}, {"depth_clip_enable=on\n", 0xff00ff00},
		{"depth_clip_enable=invalid\n", 0xff00ff00}, {"", 0xff00ff00}}}) {
		LoadPresentFixture(ini, presentClip + setting, DX12ModLoadReason::UserReload);
		Check(chain->Present(0, 0));
		Require(ReadPresentPixels(device, queue, clipChain.Get()) == std::array<UINT,2>{color,color},
			"standalone Present clips outside geometry by default and reloads the explicit depth clip setting");
	}
	// At the center of a one-pixel viewport the unbiased depth is 0.5 and dz/dx is 0.5.
	// Emit both windings so the rasterizer default of a stream without that subobject works too.
	const std::string inclined =
		"uint k=i%3;if(i>=3)k=2-k;return float4(k==1?3:-1,k==2?3:-1,k==1?1.25:0.25,1);}";
	std::ofstream(dir / "inclined.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{" << inclined;
	const std::string gameInclined = constants + "float4 main(uint i:SV_VertexID):SV_Position{"
		"if(hide)return float4(0,0,0,1);" + inclined;
	ComPtr<ID3DBlob> inclinedVs;
	Check(D3DCompile(gameInclined.data(), gameInclined.size(), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &inclinedVs, nullptr));
	auto biasedDesc = desc;
	biasedDesc.VS = {inclinedVs->GetBufferPointer(), inclinedVs->GetBufferSize()};
	biasedDesc.DSVFormat = DXGI_FORMAT_D16_UNORM;
	biasedDesc.DepthStencilState.DepthEnable = TRUE;
	biasedDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	biasedDesc.RasterizerState.DepthBias = 8192;
	ComPtr<ID3D12PipelineState> biasedPipeline, defaultBiasPipeline;
	Check(wrapped->CreateGraphicsPipelineState(&biasedDesc, IID_PPV_ARGS(&biasedPipeline)));
	std::vector<std::byte> biasStream;
	layout.Write(biasStream, dx12stream::Root, root.Get(), true);
	layout.Write(biasStream, dx12stream::VS, biasedDesc.VS, true);
	layout.Write(biasStream, dx12stream::PS, desc.PS, true);
	layout.Write(biasStream, dx12stream::Topology, desc.PrimitiveTopologyType, true);
	layout.Write(biasStream, dx12stream::Targets, D3D12_RT_FORMAT_ARRAY{{surface.Format}, 1}, true);
	layout.Write(biasStream, dx12stream::DepthFormat, biasedDesc.DSVFormat, true);
	layout.Write(biasStream, dx12stream::Depth, biasedDesc.DepthStencilState, true);
	const D3D12_PIPELINE_STATE_STREAM_DESC biasStreamDesc{biasStream.size(), biasStream.data()};
	Check(device2->CreatePipelineState(&biasStreamDesc, IID_PPV_ARGS(&defaultBiasPipeline)));
	std::vector<ComPtr<ID3D12PipelineState>> biasSources{biasedPipeline, defaultBiasPipeline};
	const auto addExtendedBias = [&](auto field, auto raster) {
		raster.FillMode = D3D12_FILL_MODE_SOLID;
		raster.CullMode = D3D12_CULL_MODE_BACK;
		raster.DepthClipEnable = TRUE;
		raster.DepthBias = 8192.5f;
		auto extended = biasStream;
		layout.Write(extended, field, raster, true);
		const D3D12_PIPELINE_STATE_STREAM_DESC extendedDesc{extended.size(), extended.data()};
		ComPtr<ID3D12PipelineState> pso;
		Check(device2->CreatePipelineState(&extendedDesc, IID_PPV_ARGS(&pso)));
		biasSources.push_back(std::move(pso));
	};
	D3D12_FEATURE_DATA_D3D12_OPTIONS16 biasOptions{};
	D3D12_FEATURE_DATA_D3D12_OPTIONS19 rasterOptions{};
	if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &biasOptions, sizeof(biasOptions))) &&
		biasOptions.DynamicDepthBiasSupported)
		addExtendedBias(dx12stream::Raster1, D3D12_RASTERIZER_DESC1{});
	if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &rasterOptions, sizeof(rasterOptions))) &&
		rasterOptions.RasterizerDesc2Supported && biasOptions.DynamicDepthBiasSupported)
		addExtendedBias(dx12stream::Raster2, D3D12_RASTERIZER_DESC2{});
	std::printf("Depth bias rasterizer1=%d rasterizer2=%d\n", !!biasOptions.DynamicDepthBiasSupported,
		!!(rasterOptions.RasterizerDesc2Supported && biasOptions.DynamicDepthBiasSupported));
	auto depthSurface = surface;
	depthSurface.Format = biasedDesc.DSVFormat;
	depthSurface.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_CLEAR_VALUE depthClear{};
	depthClear.Format = depthSurface.Format;
	depthClear.DepthStencil.Depth = 0.56f;
	ComPtr<ID3D12Resource> depthTarget;
	Check(device->CreateCommittedResource(&heaps, D3D12_HEAP_FLAG_NONE, &depthSurface, D3D12_RESOURCE_STATE_DEPTH_WRITE,
		&depthClear, IID_PPV_ARGS(&depthTarget)));
	const D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
	ComPtr<ID3D12DescriptorHeap> dsvHeap;
	Check(device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&dsvHeap)));
	const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateDepthStencilView(depthTarget.Get(), nullptr, dsv);
	const char *biasSettings[] = {"depth_bias=8192\n", "depth_bias=0\n",
		"depth_bias=16384\ndepth_bias_clamp=\ndepth_bias_clamp=0.02\ndepth_bias_clamp=0\n",
		"depth_bias=0\nslope_scaled_depth_bias=1\n", "depth_bias=0\nslope_scaled_depth_bias=$slope\ndepth_bias_clamp=0.01\n",
		"depth_bias=invalid\ndepth_bias=0\n", "depth_bias=0\nslope_scaled_depth_bias=-1\ndepth_bias_clamp=-0.05\n",
		"depth_bias=-8192.9 * 2\n"};
	std::ostringstream biasConfig;
	biasConfig << "global $x=0\nglobal $slope=1\n[ShaderOverrideBias]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength) << '\n';
	for (size_t i = 0; i < std::size(biasSettings); ++i)
		biasConfig << "post run=CustomShaderBias" << i << '\n';
	for (size_t i = 0; i < std::size(biasSettings); ++i)
		biasConfig << "[CustomShaderBias" << i << "]\nvs=inclined.hlsl\nps=pre.hlsl\n"
			<< biasSettings[i] << "if $x == " << i << "\npost draw=6,0\nendif\n";
	LoadPresentFixture(ini, biasConfig.str(), DX12ModLoadReason::UserReload);
	for (const auto &source : biasSources) {
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		begin(list, source.Get());
		list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
		list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.56f, 0, 0, nullptr);
		const D3D12_RECT lowDepth{6,0,8,1};
		list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.4f, 0, 1, &lowDepth);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			const D3D12_RECT rect{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &rect);
			list->RSSetViewports(1, &viewport);
			const UINT arguments[]{x != 8, 1};
			list->SetGraphicsRoot32BitConstants(0, 2, arguments, 0);
			Vm::SetGlobal(L"$x", x);
			list->DrawInstanced(6, 1, 0, 0);
		}
		finish(game);
		const UINT red = 0xff0000ff;
		const bool biased = source.Get() != defaultBiasPipeline.Get();
		Require(submit(game) == std::array<UINT,width>{0,red,red,0,red,biased ? 0u : red,0,red,biased ? 0u : 0xff00ff00u},
			"D16 separates integer bias, slope bias and signed clamp on traditional and stream pipelines");
	}
	if (biasOptions.DynamicDepthBiasSupported) {
		std::ostringstream dynamicConfig;
		dynamicConfig << "[ShaderOverrideDynamic]\nhash=" << std::hex
			<< DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)
			<< "\npost run=CustomShaderBias\n[CustomShaderBias]\nvs=inclined.hlsl\nps=pre.hlsl\ndepth_bias=0\npost draw=6,0\n";
		LoadPresentFixture(ini, dynamicConfig.str(), DX12ModLoadReason::UserReload);
		auto dynamicDesc = biasedDesc;
		dynamicDesc.Flags = D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
		ComPtr<ID3D12PipelineState> dynamicPipeline;
		Check(wrapped->CreateGraphicsPipelineState(&dynamicDesc, IID_PPV_ARGS(&dynamicPipeline)));
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		ComPtr<ID3D12GraphicsCommandList9> list9;
		Check(game.list.As(&list9));
		begin(list, dynamicPipeline.Get());
		list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
		list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.56f, 0, 0, nullptr);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list9->RSSetDepthBias(-8192, 0, 0);
		for (LONG x = 0; x < 2; ++x) {
			const D3D12_RECT rect{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &rect);
			list->RSSetViewports(1, &viewport);
			const UINT arguments[]{x == 0, 1};
			list->SetGraphicsRoot32BitConstants(0, 2, arguments, 0);
			(x == 0 ? list : native)->DrawInstanced(6, 1, 0, 0);
		}
		finish(game);
		Require(submit(game) == std::array<UINT,width>{0,0xff00ff00},
			"skipping a static bias override preserves the game's current RSSetDepthBias for its next native draw");
	}
	const std::string biasPass = "[Present]\npost run=CustomShaderBiasPass\n"
		"[CustomShaderBiasPass]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\ndraw=3,0\n";
	for (bool configured : {true, false}) {
		LoadPresentFixture(ini, biasPass + (configured ?
			"depth_bias=2.9 * 2\ndepth_bias_clamp=-0.125\nslope_scaled_depth_bias=1.5\n" :
			"depth_bias=invalid\ndepth_bias_clamp=invalid\n"), DX12ModLoadReason::UserReload);
		const auto elements = gCustomShaderElementSnapshot.load();
		const auto spec = std::find_if(elements->begin(), elements->end(), [](const auto &entry) {
			return !_wcsicmp(entry.first.c_str(), L"CustomShaderBiasPass");
		});
		Require(spec != elements->end(), "publish the standalone Present depth bias element");
		D3D12_RASTERIZER_DESC raster{};
		Bunny::DX12CustomShaderPipelineAssembler::FillRasterizerDesc(spec->second, &raster);
		Require(raster.DepthBias == (configured ? 5 : 0) && raster.DepthBiasClamp == (configured ? -0.125f : 0.0f) &&
			raster.SlopeScaledDepthBias == (configured ? 1.5f : 0.0f), "standalone Present builds all three bias fields on reload");
		Check(chain->Present(0, 0));
		Require(ReadPresentPixels(device, queue, clipChain.Get()) == std::array<UINT,2>{0xff0000ff,0xff0000ff},
			"standalone Present submits its color-only pipeline with the configured bias");
	}
	// Zero source alpha leaves all four samples untouched only when alpha-to-coverage is enabled.
	std::ofstream(dir / "coverage.hlsl") << constants << "float4 main():SV_Target{return float4(1,0,0,green);}";
	std::ostringstream coverageConfig;
	coverageConfig << "global $x=0\nglobal $coverage=1\n[ShaderOverrideCoverage]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength) << '\n';
	for (const char *name : {"Enabled", "Disabled", "Inherited", "Invalid", "OneSample", "TwoSamples", "InvalidMask"})
		coverageConfig << "post run=CustomShader" << name << '\n';
	const auto coverageShader = [&](const char *name, const char *setting, const char *condition) {
		coverageConfig << "[CustomShader" << name << "]\nvs=custom-vs.hlsl\nps=coverage.hlsl\n"
			<< setting << "if " << condition << "\npost draw=3,0\nendif\n";
	};
	coverageShader("Enabled", "alpha_to_coverage=$coverage == 1\nsample_mask=0xFFFFFFFF\n", "$x == 0 || $x == 4");
	coverageShader("Disabled", "alpha_to_coverage=OFF\n", "$x == 1");
	coverageShader("Inherited", "", "$x == 2");
	coverageShader("Invalid", "alpha_to_coverage=not_a_boolean\n", "$x == 3");
	coverageShader("OneSample", "sample_mask=\nsample_mask=12\nsample_mask=0\n", "$x == 6"); // Only bit 1 is within 4x MSAA.
	coverageShader("TwoSamples", "sample_mask=A\n", "$x == 7");
	coverageShader("InvalidMask", "sample_mask=1oops\nsample_mask=F\n", "$x == 8");
	LoadPresentFixture(ini, coverageConfig.str(), DX12ModLoadReason::UserReload);
	auto msaaDesc = surface;
	msaaDesc.SampleDesc.Count = 4;
	ComPtr<ID3D12Resource> msaa;
	Check(device->CreateCommittedResource(&heaps, D3D12_HEAP_FLAG_NONE, &msaaDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
		&clearValue, IID_PPV_ARGS(&msaa)));
	device->CreateRenderTargetView(msaa.Get(), nullptr, rtv);
	auto coverageDesc = desc;
	coverageDesc.SampleDesc = msaaDesc.SampleDesc;
	coverageDesc.SampleMask = 3;
	coverageDesc.BlendState.AlphaToCoverageEnable = TRUE;
	coverageDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
	ComPtr<ID3D12PipelineState> enabledPso, defaultStreamPso, maskedStreamPso;
	Check(wrapped->CreateGraphicsPipelineState(&coverageDesc, IID_PPV_ARGS(&enabledPso)));
	// The stream has no blend subobject; enabling coverage must append one even without color blending.
	layout.Write(stream, dx12stream::Samples, msaaDesc.SampleDesc, true);
	const D3D12_PIPELINE_STATE_STREAM_DESC msaaStream{stream.size(), stream.data()};
	Check(device2->CreatePipelineState(&msaaStream, IID_PPV_ARGS(&defaultStreamPso)));
	layout.Write(stream, dx12stream::Mask, 1u, true);
	const D3D12_PIPELINE_STATE_STREAM_DESC maskedStream{stream.size(), stream.data()};
	Check(device2->CreatePipelineState(&maskedStream, IID_PPV_ARGS(&maskedStreamPso)));
	const auto resolveMsaa = [&](ID3D12GraphicsCommandList *list) {
		D3D12_RESOURCE_BARRIER resolve[2]{};
		resolve[0].Transition = {msaa.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
		resolve[1].Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST};
		list->ResourceBarrier(2, resolve);
		list->ResolveSubresource(target.Get(), 0, msaa.Get(), 0, surface.Format);
		for (auto &barrier : resolve)
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(2, resolve);
	};
	for (auto *source : {enabledPso.Get(), defaultStreamPso.Get(), maskedStreamPso.Get()}) {
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		begin(list, source);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			const D3D12_RECT rect{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &rect);
			list->RSSetViewports(1, &viewport);
			const UINT arguments[]{x != 5, x >= 4};
			list->SetGraphicsRoot32BitConstants(0, 2, arguments, 0);
			Vm::SetGlobal(L"$x", x);
			list->DrawInstanced(3, 1, 0, 0);
		}
		resolveMsaa(list);
		finish(game);
		const bool gameCoverage = source == enabledPso.Get();
		const UINT gameLevel = gameCoverage ? 128 : source == maskedStreamPso.Get() ? 64 : 255;
		const UINT transparentRed = gameCoverage ? 0 : gameLevel;
		const auto color = [gameCoverage](UINT red, UINT green, UINT alpha) {
			return red | (green << 8) | (gameCoverage ? 0 : alpha << 24);
		};
		Require(submit(game) == std::array<UINT,width>{0,gameLevel,transparentRed,transparentRed,
			color(255,0,255),color(0,gameLevel,gameLevel),color(64,0,64),color(128,0,128),color(gameLevel,0,gameLevel)},
			"4x MSAA resolves coverage and hexadecimal masks while preserving the game's mask, write channels and PSO");
	}
	TestGameLineRasterization(wrapped.Get(), device2.Get(), desc, ini, biasOptions, rasterOptions, [&](ID3D12PipelineState *pso) {
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		begin(list, pso);
		const D3D12_VIEWPORT viewport{0, 0, width, 1, 0, 1};
		const D3D12_RECT scissor{0, 0, width, 1};
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
		const UINT args[]{1, 0}; // The calling VS hides the original line during the mod pass.
		list->SetGraphicsRoot32BitConstants(0, 2, args, 0);
		list->DrawInstanced(2, 1, 0, 0);
		resolveMsaa(list);
		finish(game);
		return submit(game);
	});
	DXGI_SWAP_CHAIN_DESC chainDesc{};
	Check(chain->GetDesc(&chainDesc));
	const auto height = chainDesc.BufferDesc.Height;
	Require(height != 0, "line fixture has a back buffer");
	std::ofstream(dir / "present-line.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{return float4(i?1:-1,"
		<< (1.0 - 2.0 * (height / 2 + 0.5) / height) << ",0,1);}";
	std::ofstream(dir / "line-clear.hlsl") << "float4 main():SV_Target{return 0;}";
	for (bool enabled : {true, false}) {
		const std::string config = "[Present]\npost run=CustomShaderClear\npost run=CustomShaderLine\n"
			"[CustomShaderClear]\nvs=custom-vs.hlsl\nps=line-clear.hlsl\ncull=none\no0=set_viewport bb\ndraw=3,0\n"
			"[CustomShaderLine]\nvs=present-line.hlsl\nps=pre.hlsl\ntopology=line_list\no0=set_viewport bb\ndraw=2,0\n";
		LoadPresentFixture(ini, config + (enabled ? "multisample_enable=1\nantialiased_line_enable=on\n" :
			"multisample_enable=invalid\n"), DX12ModLoadReason::UserReload);
		const auto elements = gCustomShaderElementSnapshot.load();
		const auto element = std::find_if(elements->begin(), elements->end(), [](const auto &entry) {
			return !_wcsicmp(entry.first.c_str(), L"CustomShaderLine");
		});
		Require(element != elements->end(), "standalone Present publishes its line element");
		D3D12_RASTERIZER_DESC raster{};
		Bunny::DX12CustomShaderPipelineAssembler::FillRasterizerDesc(element->second, &raster);
		Require(bool(raster.MultisampleEnable) == enabled && bool(raster.AntialiasedLineEnable) == enabled,
			"standalone Present applies both requested bits and restores both defaults after reload");
		Check(chain->Present(0, 0));
		const auto pixels = ReadPresentPixels(device, queue, clipChain.Get());
		Require((pixels[0] & 0xffffff) == 255 && (pixels[1] & 0xffffff) == 255,
			"standalone Present draws the horizontal line through the sampled row");
	}
	// The game and the element share the game's two-stream input layout. Neither
	// shader synthesizes COLOR from SV_VertexID, so the pixels identify the live VBs.
	const std::string colorVs =
		"struct V{float4 pos:SV_Position;float3 rgb:COLOR;};"
		"V main(uint i:SV_VertexID,float4 lo:COLOR0,float4 hi:COLOR1){V o;"
		"o.pos=float4(i==1?3:-1,i==2?3:-1,0,1);o.rgb=float3(lo.r,hi.g,hi.b);return o;}";
	const std::string colorPs = "float4 main(float4 pos:SV_Position,float3 rgb:COLOR):SV_Target{return float4(rgb,1);}";
	std::ofstream(dir / "vertex-colors.hlsl") << colorVs;
	std::ofstream(dir / "pixel-colors.hlsl") << colorPs;
	ComPtr<ID3DBlob> streamVs, streamPs;
	Check(D3DCompile(colorVs.data(), colorVs.size(), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &streamVs, nullptr));
	Check(D3DCompile(colorPs.data(), colorPs.size(), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &streamPs, nullptr));
	const D3D12_INPUT_ELEMENT_DESC colors[] = {
		{"COLOR",0,DXGI_FORMAT_R8G8B8A8_UNORM,0,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
		{"COLOR",1,DXGI_FORMAT_R8G8B8A8_UNORM,31,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
	};
	auto colorDesc = desc;
	colorDesc.InputLayout = {colors, ARRAYSIZE(colors)};
	colorDesc.VS = {streamVs->GetBufferPointer(), streamVs->GetBufferSize()};
	colorDesc.PS = {streamPs->GetBufferPointer(), streamPs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> traditionalColors, streamColors;
	Require(SUCCEEDED(wrapped->CreateGraphicsPipelineState(&colorDesc, IID_PPV_ARGS(&traditionalColors))),
		"create the game's traditional two-stream color pipeline");
	std::vector<std::byte> colorStream;
	layout.Write(colorStream, dx12stream::Root, root.Get(), true);
	layout.Write(colorStream, dx12stream::VS, colorDesc.VS, true);
	layout.Write(colorStream, dx12stream::PS, colorDesc.PS, true);
	layout.Write(colorStream, dx12stream::Input, colorDesc.InputLayout, true);
	layout.Write(colorStream, dx12stream::Topology, colorDesc.PrimitiveTopologyType, true);
	layout.Write(colorStream, dx12stream::Raster, colorDesc.RasterizerState, true);
	layout.Write(colorStream, dx12stream::Targets, D3D12_RT_FORMAT_ARRAY{{surface.Format}, 1}, true);
	const D3D12_PIPELINE_STATE_STREAM_DESC colorStreamDesc{colorStream.size(), colorStream.data()};
	Require(SUCCEEDED(device2->CreatePipelineState(&colorStreamDesc, IID_PPV_ARGS(&streamColors))),
		"create the game's two-stream color pipeline from a stream");
	const auto writeColors = [&](UINT color) {
		const std::array<UINT, 6> bytes{color,0,color,0,color,0};
		std::ofstream(dir / "vertex-colors.buf", std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), sizeof(bytes));
	};
	writeColors(0xff0000);
	std::ostringstream vertexConfig;
	vertexConfig << "global $x=0\n[ShaderOverrideColors]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(colorDesc.PS.pShaderBytecode, colorDesc.PS.BytecodeLength)
		<< "\npre run=CommandListOuterColors\npost run=CustomShaderColors\n"
		"[CommandListOuterColors]\nif $x == 5\nvb31=ResourceColors\nrun=CustomShaderInnerColors\nendif\n"
		"[CustomShaderInnerColors]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\nvb31=null\ndraw=3,0\n"
		"[ResourceRed]\nformat=R8G8B8A8_UNORM\ndata=R32_UINT 255 255 255\n"
		"[ResourceColors]\nstride=8\nfilename=vertex-colors.buf\n"
		"[ResourceOversizedStride]\nstride=2049\nfilename=vertex-colors.buf\n"
		"[CustomShaderColors]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\ncull=none\n"
		"if $x < 2\nvb31=ref ResourceColors\nvb0=ResourceRed\n"
		"if vb31->stride == 8 && vb31->size == 24 && vb0->stride == 4\ndraw=3,0\nendif\nendif\n"
		"if $x == 2\nvb0=ResourceRed\ndrawindexed=3,1,0\nendif\n"
		"if $x == 3\nvb0=ResourceRed\nvb31=null\nif vb31->stride == -2\ndraw=3,0\nendif\nendif\n"
		"if $x == 4\nvb31=ResourceColors\ndraw=3,0\nvb31=ResourceMissing\ndraw=3,0\nendif\n"
		"if $x == 5\nvb31=ResourceOversizedStride\ndraw=3,0\nendif\n"
		"if $x == 6\nvb31=ResourceColors\ndraw=3,0\nendif\n";
	const auto gameVB = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 3 * sizeof(UINT));
	Check(gameVB->Map(0, nullptr, &mapped));
	const std::array<UINT, 3> greens{0xff00,0xff00,0xff00};
	std::memcpy(mapped, greens.data(), sizeof(greens));
	gameVB->Unmap(0, nullptr);
	const D3D12_VERTEX_BUFFER_VIEW gameView{gameVB->GetGPUVirtualAddress(), sizeof(greens), sizeof(UINT)};
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	const auto recordColors = [&](List &game, ID3D12PipelineState *source) {
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, source);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		list->IASetVertexBuffers(0, 1, &gameView);
		native->IASetVertexBuffers(31, 1, &gameView); // Unknown to the wrapper until x=1.
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			if (x == 1 || x == 8)
				list->IASetVertexBuffers(31, 1, &gameView);
			if (x == 6)
				list->IASetVertexBuffers(31, 1, nullptr);
			const D3D12_RECT clip{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &clip);
			list->RSSetViewports(1, &viewport);
			Vm::SetGlobal(L"$x", x);
			(x >= 7 ? native : list)->DrawInstanced(3, 1, 0, 0);
		}
		finish(game);
	};
	constexpr UINT green = 0xff00ff00, blue = 0xffff0000, black = 0xff000000, red = 0xff0000ff;
	const auto checkVertexColors = [&](List &game, UINT fileColor) {
		Require(submit(game) == std::array<UINT,width>{green, fileColor | 255, green | 255, red, fileColor,
			fileColor, fileColor, black, green}, "scoped vertex slots, null, invalid source, complete restore and retained upload");
	};
	LoadPresentFixture(ini, vertexConfig.str(), DX12ModLoadReason::UserReload);
	List oldColors(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(oldColors, traditionalColors.Get());
	checkVertexColors(oldColors, blue);
	writeColors(0xff00);
	LoadPresentFixture(ini, vertexConfig.str(), DX12ModLoadReason::UserReload);
	checkVertexColors(oldColors, blue);
	List newColors(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(newColors, streamColors.Get());
	checkVertexColors(newColors, green);
	LoadPresentFixture(ini, "", DX12ModLoadReason::UserReload);
	Require(!(DX12HotPathState::iaPropertyEpoch.load() & 1), "removing the game shader disables IA slot observation");
	writeColors(0xff0000);
	std::ostringstream vertexOnly;
	vertexOnly << "[ShaderOverrideVertexOnly]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(colorDesc.PS.pShaderBytecode, colorDesc.PS.BytecodeLength)
		<< "\npost run=CustomShaderVertexOnly\n[CustomShaderVertexOnly]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\n"
		"vb31=ResourceColors\ndraw=3,0\n[ResourceColors]\nstride=8\nfilename=vertex-colors.buf\n";
	LoadPresentFixture(ini, vertexOnly.str(), DX12ModLoadReason::UserReload);
	List vertexOnlyList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(vertexOnlyList, traditionalColors.Get());
	Require(submit(vertexOnlyList) == std::array<UINT,width>{green,blue,blue,blue,blue,blue,blue,black,green},
		"a fixed local VB alone enables IA observation for an ordinary non-indexed game draw");
	std::ofstream(dir / "empty-colors.buf", std::ios::binary).close();
	std::ostringstream optionalColors;
	optionalColors << "global $x=0\n[ShaderOverrideOptionalColors]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(colorDesc.PS.pShaderBytecode, colorDesc.PS.BytecodeLength)
		<< "\npre run=CommandListOptionalOuter\npost run=CommandListOptionalPost\n"
		"[CommandListOptionalOuter]\nResourceCleared=null\nif $x == 5\nvb31=ResourceColors\n"
		"handling=skip\nrun=CustomShaderOptionalColors\nendif\n"
		"[CommandListOptionalPost]\nif $x != 5\nrun=CustomShaderOptionalColors\nendif\n"
		"[ResourceCleared]\n[ResourceEmpty]\n[ResourceMissingFile]\nfilename=missing-colors.buf\n"
		"[ResourceEmptyFile]\nfilename=empty-colors.buf\n"
		"[ResourceWide]\nstride=2049\ndata=R32_UINT 255 255 255\n"
		"[ResourceRed]\nformat=R8G8B8A8_UNORM\ndata=R32_UINT 255 255 255\n"
		"[ResourceColors]\nstride=8\nfilename=vertex-colors.buf\n"
		"[CustomShaderOptionalColors]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\nvb0=ResourceRed\n"
		"if $x == 0\nvb31=ref ResourceCleared unless_null\ndraw=3,0\nendif\n"
		"if $x == 1\nvb31=ResourceColors\nvb31=null unless_null\nif vb31->stride == -2\ndraw=3,0\nendif\nendif\n"
		"if $x == 2\nvb31=ref unless_null ResourceColors\nvb31=ResourceEmpty unless_null\n"
		"if vb31->stride == 8 && vb31->size == 24\ndraw=3,0\nendif\nendif\n"
		"if $x == 3\nvb31=ResourceColors\nvb31=ResourceUndefined unless_null\n"
		"vb31=ResourceMissingFile unless_null\nvb31=ResourceEmptyFile unless_null\ndraw=3,0\nendif\n"
		"if $x == 4\nvb31=ResourceColors\nvb31=ResourceWide unless_null\nvb31=unless_null ref ResourceCleared\ndraw=3,0\nendif\n"
		"if $x == 5\nvb31=unless_null ResourceEmpty\nif vb31->stride == 8\ndraw=3,0\nendif\nendif\n"
		"if $x == 6\nvb31=ResourceColors ref unless_null\npost vb31=ref ResourceCleared unless_null\npost draw=3,0\nendif\n";
	const auto checkOptionalColors = [&](List &game, UINT fileColor) {
		Require(submit(game) == std::array<UINT,width>{green | 255, red, fileColor | 255, fileColor | 255, green,
			fileColor | 255, fileColor | 255, black, green},
			"unless_null preserves only resolved empty sources, including caller bindings and previous binding failures");
	};
	LoadPresentFixture(ini, optionalColors.str(), DX12ModLoadReason::UserReload);
	List oldOptional(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(oldOptional, traditionalColors.Get());
	checkOptionalColors(oldOptional, blue);
	writeColors(0xff00);
	LoadPresentFixture(ini, optionalColors.str(), DX12ModLoadReason::UserReload);
	checkOptionalColors(oldOptional, blue);
	List newOptional(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(newOptional, streamColors.Get());
	checkOptionalColors(newOptional, green);
	std::ofstream(dir / "optional-names.ini") << "namespace=Colors\n"
		"[ResourceLookup]\nstride=4\ndata=R32_UINT 65280 65280 65280\n"
		"[CustomShaderLocal]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\n"
		"vb0=ResourceRed unless_null\nvb31=ResourceLookup unless_null\ndraw=3,0\n"
		"[CustomShaderGlobal]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\n"
		"vb0=ResourceRed unless_null\nvb31=ResourceGlobalOnly unless_null\ndraw=3,0\n";
	std::ofstream(dir / "optional-spaces.ini") << "namespace=Color Source.ini\n"
		"[ResourceLookup]\nstride=4\ndata=R32_UINT 65280 65280 65280\n";
	std::ostringstream names;
	names << "global $x=0\n[Include]\ninclude=optional-names.ini\ninclude=optional-spaces.ini\n[ShaderOverrideNames]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(colorDesc.PS.pShaderBytecode, colorDesc.PS.BytecodeLength)
		<< "\npost run=CommandListNames\n[CommandListNames]\n"
		"if $x == 1\nrun=CustomShader\\Colors\\Local\nendif\nif $x == 2\nrun=CustomShader\\Colors\\Global\nendif\n"
		"if $x == 3\nrun=CustomShaderAbsolute\nendif\nif $x == 4\nrun=CustomShaderOutsideIA\nendif\n"
		"[ResourceRed]\nformat=R8G8B8A8_UNORM\ndata=R32_UINT 255 255 255\n"
		"[ResourceLookup]\nstride=4\ndata=R32_UINT 16711680 16711680 16711680\n"
		"[ResourceGlobalOnly]\nstride=4\ndata=R32_UINT 16711680 16711680 16711680\n"
		"[CustomShaderAbsolute]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\n"
		"vb0=ResourceRed unless_null\nvb31=ref Resource\\Color Source.ini\\Lookup unless_null\n"
		"vb31=ref Resource\\Color Source.ini\\Missing unless_null\ndraw=3,0\n"
		"[CustomShaderOutsideIA]\nvs=vertex-colors.hlsl\nps=pixel-colors.hlsl\n"
		"vb0=ResourceRed unless_null\nvb32=ResourceUndefined unless_null\ndraw=3,0\n";
	LoadPresentFixture(ini, names.str(), DX12ModLoadReason::UserReload);
	List namespaced(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(namespaced, streamColors.Get());
	Require(submit(namespaced) == std::array<UINT,width>{green, green | 255, blue | 255, green | 255,
		green, green, black, black, green}, "optional vertex references use local, global and absolute resource names");
	std::ofstream(dir / "abort-blue.hlsl") << "float4 main():SV_Target{return float4(0,0,1,1);}";
	const auto loadAbort = [&](unsigned quota) {
		const auto hash = DX12ModHashShaderBytecode(desc.VS.pShaderBytecode, desc.VS.BytecodeLength);
		LoadPresentFixture(ini, migoto::tests::GraphicsAbortIni(hash, quota), DX12ModLoadReason::UserReload);
	};
	const auto &counters = migoto::tests::graphicsAbortCounters;
	const auto recordAbort = [&](List &game) {
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, pipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VIEWPORT viewport{0,0,width,1,0,1};
		list->RSSetViewports(1, &viewport);
		std::array<unsigned, 7> effects{};
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			const D3D12_RECT clip{x,0,x+1,1};
			list->RSSetScissorRects(1, &clip);
			const UINT args[]{UINT(x >= 3 && x < 7), 1};
			list->SetGraphicsRoot32BitConstants(0, 2, args, 0);
			if (x >= 7) {
				native->DrawInstanced(3, 1, 0, 0);
				continue;
			}
			Vm::SetGlobal(L"$x", x);
			for (const auto *name : counters)
				Vm::SetGlobal(name, 0);
			list->DrawInstanced(3, 1, 0, 0);
			for (unsigned i = 0; i < counters.size(); ++i) {
				const auto count = vm.Evaluate(counters[i]);
				if (count == 1)
					effects[x] |= 1u << i;
				else if (count != 0)
					effects[x] |= 0x100; // A linked group ran more than once.
			}
		}
		finish(game);
		std::printf("Game shader dynamic abort effects:");
		for (unsigned effect : effects)
			std::printf(" %03x", effect);
		std::printf("\n");
		return effects;
	};
	const auto &expectedEffects = migoto::tests::graphicsAbortEffects;
	const std::array<UINT,width> quotaOne{green,red,red,red,blue,red,red,green,green};
	const std::array<UINT,width> quotaTwo{green,red,red,red,blue,blue,red,green,green};
	loadAbort(1);
	List oldAbort(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto oldEffects = recordAbort(oldAbort);
	Require(submit(oldAbort) == quotaOne && oldEffects == expectedEffects,
		"nested abort keeps submitted pre-draws, skip, independent stages and the first reachable shader allowance");
	loadAbort(2);
	Require(submit(oldAbort) == quotaOne, "recorded dynamic draw decisions survive reload");
	List newAbort(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto newEffects = recordAbort(newAbort);
	Require(submit(newAbort) == quotaTwo && newEffects == expectedEffects,
		"reloaded shader allowance admits the first two reachable calls without changing phase boundaries");
	LoadPresentFixture(ini,
		"global $x=0\n[ShaderRegexOrdered]\nshader_model=vs_5_0\nhandling=skip\n"
		"if $x == 0\ndraw=3,0\nrun=CustomShaderRed\npre handling=abort\nendif\n"
		"if $x == 1\nrun=CustomShaderRed\ndraw=3,0\npre handling=abort\nendif\n"
		"if $x == 2\npost draw=3,0\npost run=CustomShaderRed\npost handling=abort\nendif\n"
		"if $x == 3\npost run=CustomShaderRed\npost draw=3,0\npost handling=abort\nendif\n"
		"[ShaderRegexTail]\nshader_model=vs_5_0\nif $x == 4\npost run=CustomShaderSilent\nendif\n"
		"if $x >= 2\npost run=CustomShaderBlue\nendif\n"
		"[CustomShaderRed]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\ndraw=3,0\n"
		"[CustomShaderSilent]\nvs=custom-vs.hlsl\nps=pre.hlsl\npost handling=abort\n"
		"[CustomShaderBlue]\nvs=custom-vs.hlsl\nps=abort-blue.hlsl\ncull=none\ndraw=3,0\n",
		DX12ModLoadReason::UserReload);
	List mixed(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	begin(mixed.list.Get(), pipeline.Get());
	mixed.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const UINT visibleGreen[]{0,1};
	mixed.list->SetGraphicsRoot32BitConstants(0, 2, visibleGreen, 0);
	const D3D12_VIEWPORT mixedViewport{0,0,width,1,0,1};
	mixed.list->RSSetViewports(1, &mixedViewport);
	for (LONG x = 0; x < 6; ++x) {
		const D3D12_RECT clip{x,0,x+1,1};
		mixed.list->RSSetScissorRects(1, &clip);
		Vm::SetGlobal(L"$x", x);
		mixed.list->DrawInstanced(3, 1, 0, 0);
	}
	finish(mixed);
	Require(submit(mixed) == std::array<UINT,width>{red,green,red,green,0,blue},
		"standalone matching regexes preserve ordinary and custom draw order on both sides of the native draw");
	// The only draws in either VS/PS element belong to a named grandchild.
	// Half alpha distinguishes the element's PSO from a draw on the game PSO.
	std::ofstream(dir / "geometry-colors.hlsl") <<
		"float4 main(float4 pos:SV_Position,float3 rgb:COLOR):SV_Target{return float4(rgb,0.5);}";
	writeLocalIndices(false);
	const auto geometryHash = DX12ModHashShaderBytecode(colorDesc.PS.pShaderBytecode, colorDesc.PS.BytecodeLength);
	const auto recordGeometry = [&](List &game, ID3D12PipelineState *source, bool autoCount) {
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, source);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		list->IASetVertexBuffers(0, 1, &gameView);
		list->IASetVertexBuffers(31, 1, &gameView);
		std::array<unsigned, 7> effects{};
		for (LONG x = 0; x < static_cast<LONG>(width); ++x) {
			const D3D12_RECT clip{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &clip);
			list->RSSetViewports(1, &viewport);
			if (x == 7) {
				native->DrawIndexedInstanced(3, 1, 1, 0, 0);
			} else if (x == 8) {
				native->DrawInstanced(3, 1, 0, 0);
			} else {
				Vm::SetGlobal(L"$x", x);
				Vm::SetGlobal(L"$outer", 0);
				Vm::SetGlobal(L"$fresh", 0);
				list->DrawInstanced(3, autoCount ? 2 : 1, 0, autoCount ? 5 : 0);
				const auto outer = vm.Evaluate(L"$outer"), fresh = vm.Evaluate(L"$fresh");
				effects[x] = (outer == 1) | ((fresh == 1) << 1);
				if ((outer != 0 && outer != 1) || (fresh != 0 && fresh != 1))
					effects[x] |= 4;
			}
		}
		finish(game);
		std::printf("Nested game geometry caller effects:");
		for (unsigned effect : effects)
			std::printf(" %u", effect);
		std::printf("\n");
		return effects;
	};
	constexpr UINT drawnRed = 0x800000ff, drawnBlue = 0x80ff0000, drawnGreen = 0x8000ff00;
	const std::array<UINT,width> firstGeometry{drawnBlue,drawnRed,drawnBlue,drawnBlue|255,drawnBlue|255,drawnBlue|255,0,green,green};
	const std::array<UINT,width> secondGeometry{drawnGreen,drawnGreen,drawnGreen,drawnGreen|255,drawnGreen|255,drawnGreen|255,0,green,green};
	for (bool autoCount : {false, true}) {
		writeColors(0xff0000);
		LoadPresentFixture(ini, migoto::tests::NestedGeometryIni(geometryHash, true, {}, autoCount), DX12ModLoadReason::UserReload);
		List oldGeometry(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		const auto oldGeometryEffects = recordGeometry(oldGeometry, traditionalColors.Get(), autoCount);
		Require(submit(oldGeometry) == firstGeometry && oldGeometryEffects == migoto::tests::nestedGeometryWithAbort,
			"named geometry inherits the element PSO, local staged IA and phase, and returns nested abort to its caller");
		writeColors(0xff00);
		LoadPresentFixture(ini, migoto::tests::NestedGeometryIni(geometryHash, false, {}, autoCount), DX12ModLoadReason::UserReload);
		Require(submit(oldGeometry) == firstGeometry, "replaying the old geometry keeps the old upload, program and admitted calls");
		List newGeometry(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		const auto newGeometryEffects = recordGeometry(newGeometry, streamColors.Get(), autoCount);
		Require(submit(newGeometry) == secondGeometry && newGeometryEffects == migoto::tests::nestedGeometryWithoutAbort,
			"reloaded geometry without abort runs the named draws on a stream PSO and charges the quota once per shader");
	}
	writeColors(0xff0000);
	LoadPresentFixture(ini, "[ShaderRegexGeometryOnly]\nshader_model=ps_5_0\npost run=CustomShaderGeometryOnly\n"
		"[CustomShaderGeometryOnly]\nvs=vertex-colors.hlsl\nps=geometry-colors.hlsl\nrun=CommandListGeometryOnly\n"
		"[CommandListGeometryOnly]\nrun=CommandListGeometrySlot\n[CommandListGeometrySlot]\nvb31=ResourceGeometryColors\ndraw=3,0\n"
		"[ResourceGeometryColors]\ntype=Buffer\nstride=8\nfilename=vertex-colors.buf\n", DX12ModLoadReason::UserReload);
	List geometryOnly(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordColors(geometryOnly, streamColors.Get());
	Require(submit(geometryOnly) == std::array<UINT,width>{green,drawnBlue,drawnBlue,drawnBlue,drawnBlue,drawnBlue,drawnBlue,black,green},
		"a regex-only game shader tracks fixed slots in its grandchild without a getter or indexed draw");
	std::filesystem::remove(dir / "geometry-colors.hlsl");
	using namespace migoto::tests;
	std::ofstream(dir / "auto-window-vs.hlsl") << geometryAutoVertexShader;
	std::ofstream(dir / "auto-window-ps.hlsl") << geometryAutoPixelShader;
	ComPtr<ID3DBlob> windowVs, windowPs;
	Check(D3DCompile(geometryAutoVertexShader, sizeof(geometryAutoVertexShader)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &windowVs, nullptr));
	Check(D3DCompile(geometryAutoPixelShader, sizeof(geometryAutoPixelShader)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &windowPs, nullptr));
	const D3D12_INPUT_ELEMENT_DESC windowLayout[]{
		{"VALUE",0,DXGI_FORMAT_R32_UINT,0,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
		{"TAG",0,DXGI_FORMAT_R32_UINT,1,0,D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA,1}
	};
	auto windowDesc = desc;
	windowDesc.InputLayout = {windowLayout, ARRAYSIZE(windowLayout)};
	windowDesc.VS = {windowVs->GetBufferPointer(),windowVs->GetBufferSize()};
	windowDesc.PS = {windowPs->GetBufferPointer(),windowPs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> windowPipeline;
	Check(wrapped->CreateGraphicsPipelineState(&windowDesc, IID_PPV_ARGS(&windowPipeline)));
	const auto windowUpload = [&](const auto &words) {
		auto buffer = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(words));
		void *contents = nullptr;
		Check(buffer->Map(0, nullptr, &contents));
		std::memcpy(contents, words.data(), sizeof(words));
		buffer->Unmap(0, nullptr);
		return buffer;
	};
	const auto windowVertices = windowUpload(std::array<UINT,7>{199,11,11,11,22,22,22});
	const auto windowInstances = windowUpload(std::array<UINT,7>{10,20,30,40,50,60,70});
	const auto windowIndices = windowUpload(std::array<UINT16,8>{3,3,0,1,2,3,4,5});
	const auto explicitVertices = windowUpload(std::array<UINT,6>{33,33,33,44,44,44});
	const auto explicitIndices = windowUpload(std::array<UINT,3>{3,4,5});
	const D3D12_VERTEX_BUFFER_VIEW instanceView{windowInstances->GetGPUVirtualAddress(),7*sizeof(UINT),sizeof(UINT)};
	const D3D12_INDEX_BUFFER_VIEW indexedWindow{windowIndices->GetGPUVirtualAddress()+2*sizeof(UINT16),3*sizeof(UINT16),DXGI_FORMAT_R16_UINT};
	const D3D12_INDEX_BUFFER_VIEW namedIndices{explicitIndices->GetGPUVirtualAddress(),3*sizeof(UINT),DXGI_FORMAT_R32_UINT};
	const D3D12_VERTEX_BUFFER_VIEW namedVertices{explicitVertices->GetGPUVirtualAddress(),6*sizeof(UINT),sizeof(UINT)};
	const auto autoWindowPixels = [&](bool nativeReference, bool zeroInstances) {
		List game(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = game.list.Get();
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		begin(list, windowPipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetVertexBuffers(1, 1, &instanceView);
		for (UINT x = 0; x < geometryAutoCases.size(); ++x) {
			const auto row = geometryAutoCases[x];
			const D3D12_VERTEX_BUFFER_VIEW window{windowVertices->GetGPUVirtualAddress()+sizeof(UINT),row.vertexBytes,sizeof(UINT)};
			list->IASetIndexBuffer(&indexedWindow);
			list->IASetVertexBuffers(0, 1, &window);
			const D3D12_RECT clip{LONG(x),0,LONG(x+1),1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &clip);
			list->RSSetViewports(1, &viewport);
			const UINT instances = zeroInstances ? 0 : row.callerInstances;
			if (nativeReference) {
				if (x == 2)
					list->IASetVertexBuffers(0, 1, &namedVertices);
				if (x >= 5)
					list->IASetIndexBuffer(x == 8 ? nullptr : &namedIndices);
				if (!row.verticesOrIndices)
					continue;
				if (x < 4)
					native->DrawInstanced(row.verticesOrIndices, 1, 0, 0);
				else if (x == 4)
					native->DrawIndexedInstanced(row.verticesOrIndices, 1, 0, 0, 0);
				else
					native->DrawIndexedInstanced(row.verticesOrIndices, instances, 0, 0, row.callerFirst);
			} else {
				Vm::SetGlobal(L"$x",x);
				list->DrawInstanced(3, instances, 0, row.callerFirst);
			}
		}
		finish(game);
		return submit(game);
	};
	LoadPresentFixture(ini, GeometryAutoWindowIni(DX12ModHashShaderBytecode(windowDesc.PS.pShaderBytecode, windowDesc.PS.BytecodeLength)), DX12ModLoadReason::UserReload);
	const auto nativeWindows = autoWindowPixels(true,false);
	const auto zeroWindows = autoWindowPixels(true,true);
	Require(!nativeWindows[0] && !nativeWindows[3] && !nativeWindows[8] &&
		(nativeWindows[1] >> 24) == 11 && (nativeWindows[2] >> 24) == 44 &&
		(nativeWindows[4] & 255) == 10 && (nativeWindows[5] & 255) == 60 && (nativeWindows[6] & 255) == 70 && (nativeWindows[7] & 255) == 20 &&
		!zeroWindows[5] && !zeroWindows[6] && !zeroWindows[7] && zeroWindows[1] == nativeWindows[1] && zeroWindows[4] == nativeWindows[4],
		"native controls distinguish IA windows, single-instance commands, first instance, instance count, and explicit null");
	const auto candidateWindows = autoWindowPixels(false,false);
	const auto candidateZero = autoWindowPixels(false,true);
	Require(candidateWindows == nativeWindows && candidateZero == zeroWindows,
		"automatic game geometry uses the effective view and inherits the instance range only for indexed-instanced auto");
	std::ostringstream outerAuto;
	outerAuto << "global $x=0\n[ShaderOverrideOuterAuto]\nhash=" << std::hex
		<< DX12ModHashShaderBytecode(windowDesc.PS.pShaderBytecode, windowDesc.PS.BytecodeLength)
		<< "\nhandling=skip\npre run=CommandListOuterAuto\n[CommandListOuterAuto]\nif $x == 0\n"
		"vb0=ResourceOuterVertices\nrun=CustomShaderOuterVertices\nelse\nib=ResourceOuterIndices\nrun=CustomShaderOuterIndices\nendif\n"
		"[CustomShaderOuterVertices]\nvs=auto-window-vs.hlsl\nps=auto-window-ps.hlsl\ncull=none\ndraw=auto\n"
		"[CustomShaderOuterIndices]\nvs=auto-window-vs.hlsl\nps=auto-window-ps.hlsl\ncull=none\ndrawindexedinstanced=auto\n"
		"[ResourceOuterVertices]\ntype=Buffer\nstride=4\nformat=R32_UINT\ndata=R32_UINT 33 33 33 44 44 44\n"
		"[ResourceOuterIndices]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT 3 4 5\n";
	LoadPresentFixture(ini, outerAuto.str(), DX12ModLoadReason::UserReload);
	List outerAutoList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *outerList = outerAutoList.list.Get();
	begin(outerList, windowPipeline.Get());
	outerList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const D3D12_VERTEX_BUFFER_VIEW gameWindows[]{{windowVertices->GetGPUVirtualAddress()+sizeof(UINT),6*sizeof(UINT),sizeof(UINT)}, instanceView};
	outerList->IASetVertexBuffers(0, 2, gameWindows);
	outerList->IASetIndexBuffer(&indexedWindow);
	for (LONG x = 0; x < 3; ++x) {
		const D3D12_RECT clip{x,0,x+1,1};
		const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
		outerList->RSSetScissorRects(1, &clip);
		outerList->RSSetViewports(1, &viewport);
		if (x == 2) {
			auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(outerList));
			native->DrawIndexedInstanced(3, 1, 0, 0, 0);
		} else {
			Vm::SetGlobal(L"$x", x);
			outerList->DrawInstanced(3, 2, 0, 5);
		}
	}
	finish(outerAutoList);
	Require(submit(outerAutoList) == std::array<UINT,width>{nativeWindows[2],nativeWindows[6],nativeWindows[4]},
		"auto counts follow outer VB/IB overrides and the next native draw sees the original game views and PSO");
	const auto recordOptionalIndices = [&](List &game, bool nativeTail = false) {
		auto *list = game.list.Get();
		begin(list, windowPipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetVertexBuffers(0, 2, gameWindows);
		list->IASetIndexBuffer(&indexedWindow);
		for (LONG x = 0; x < LONG(width); ++x) {
			const D3D12_RECT clip{x,0,x+1,1};
			const D3D12_VIEWPORT viewport{static_cast<float>(x),0,1,1,0,1};
			list->RSSetScissorRects(1, &clip);
			list->RSSetViewports(1, &viewport);
			if (nativeTail && x == LONG(width - 1)) {
				auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
				native->DrawIndexedInstanced(3, 1, 0, 0, 0);
			} else {
				Vm::SetGlobal(L"$x", x);
				list->DrawInstanced(3, 1, 0, 0);
			}
		}
		finish(game);
	};
	std::ofstream(dir / "empty-optional.ib", std::ios::binary).close();
	const auto windowHash = DX12ModHashShaderBytecode(windowDesc.PS.pShaderBytecode, windowDesc.PS.BytecodeLength);
	LoadPresentFixture(ini, OptionalIndexIni(windowHash), DX12ModLoadReason::UserReload);
	List oldIndex(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordOptionalIndices(oldIndex);
	Require(submit(oldIndex) == optionalIndexPixels, "optional IB references retain local or game views for resolved null sources");
	LoadPresentFixture(ini, OptionalIndexIni(windowHash, {}, true), DX12ModLoadReason::UserReload);
	Require(submit(oldIndex) == optionalIndexPixels, "an old graphics recording retains its optional index upload on reload");
	List reloadedIndex(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordOptionalIndices(reloadedIndex);
	const UINT first = nativeWindows[4], second = optionalIndexPixels[8];
	Require(submit(reloadedIndex) == std::array<UINT,width>{first,first,first,first,first,0,first,first,first},
		"a new graphics recording selects the replacement upload while literal null still unbinds");
	std::ofstream(dir / "optional-index-scope.ini") << "namespace=Index Source.ini\n"
		"[ResourceFirst]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT 0 1 2\n";
	std::ostringstream invalidIndices;
	invalidIndices << "global $x=0\n[Include]\ninclude=optional-index-scope.ini\n[ShaderOverrideIndexErrors]\nhash=" << std::hex << windowHash
		<< "\nhandling=skip\npre run=CommandListIndexErrors\n[CommandListIndexErrors]\nif $x == 7\nib=ResourceGood\n"
		"run=CustomShaderOuterOptionalIndex\nelse\nrun=CustomShaderInvalidIndices\nendif\n"
		"[CustomShaderOuterOptionalIndex]\nvs=auto-window-vs.hlsl\nps=auto-window-ps.hlsl\ncull=none\n"
		"ib=ref ResourceEmpty unless_null\ndrawindexed=3,0,0\n"
		"[CustomShaderInvalidIndices]\nvs=auto-window-vs.hlsl\nps=auto-window-ps.hlsl\ncull=none\nib=ResourceGood\n"
		"if $x == 0\nib=ResourceWrongFormat unless_null\nendif\nif $x == 1\nib=ResourceMissingFile\nendif\n"
		"if $x == 2\nib=ResourceUndefined\nendif\nif $x == 3\nib=ResourceWrongFormat\nib=ResourceEmpty unless_null\nendif\n"
		"if $x == 4\nib=ResourceWrongFormat\nib=ResourceGood unless_null\nendif\n"
		"if $x == 5\nib=null unless_null\nib=ResourceEmpty unless_null\nendif\n"
		"if $x == 6\nib=ref Resource\\Index Source.ini\\First unless_null\nib=ref Resource\\Index Source.ini\\Missing unless_null\nendif\n"
		"drawindexed=3,0,0\n[ResourceGood]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT 3 4 5\n"
		"[ResourceWrongFormat]\ntype=Buffer\nformat=R32_FLOAT\ndata=R32_UINT 3 4 5\n"
		"[ResourceMissingFile]\ntype=Buffer\nformat=R32_UINT\nfilename=no-indices.buf\n[ResourceEmpty]\n";
	LoadPresentFixture(ini, invalidIndices.str(), DX12ModLoadReason::UserReload);
	List invalidIndexList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordOptionalIndices(invalidIndexList, true);
	Require(submit(invalidIndexList) == std::array<UINT,width>{0,0,0,0,second,0,first,second,first},
		"invalid and mandatory missing IBs block indexed draws until a usable rebind and the native IB is restored");
	std::filesystem::remove(dir / "optional-index-scope.ini");
	std::filesystem::remove(dir / "empty-optional.ib");
	std::filesystem::remove(dir / "auto-window-vs.hlsl");
	std::filesystem::remove(dir / "auto-window-ps.hlsl");
	// Recording counts belong to the list object, including calls before enabling a Mod.
	LoadPresentFixture(ini, "");
	const char countCs[] = "[numthreads(1,1,1)] void main(){}";
	ComPtr<ID3DBlob> countCode;
	Check(D3DCompile(countCs, sizeof(countCs) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &countCode, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC countDesc{};
	countDesc.pRootSignature = root.Get();
	countDesc.CS = {countCode->GetBufferPointer(), countCode->GetBufferSize()};
	ComPtr<ID3D12PipelineState> countPipeline;
	Check(wrapped->CreateComputePipelineState(&countDesc, IID_PPV_ARGS(&countPipeline)));
	const auto bindCountDraw = [&](List &game) {
		auto *list = game.list.Get();
		list->SetPipelineState(pipeline.Get());
		list->SetGraphicsRootSignature(root.Get());
		const UINT args[]{1,1};
		list->SetGraphicsRoot32BitConstants(0, 2, args, 0);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		const D3D12_VIEWPORT viewport{0,0,width,1,0,1};
		const D3D12_RECT rect{0,0,width,1};
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &rect);
	};
	const auto bindCountDispatch = [&](List &game) {
		game.list->SetPipelineState(countPipeline.Get());
		game.list->SetComputeRootSignature(root.Get());
	};
	List countA(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT), countB(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	bindCountDraw(countA);
	countA.list->DrawInstanced(0, 0, 0, 0);
	auto *countNative = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(countA.list.Get()));
	countNative->DrawInstanced(0, 0, 0, 0); // An original callback bypasses the wrapper.
	bindCountDispatch(countA);
	countA.list->Dispatch(0, 1, 1);
	List countBundle(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_BUNDLE);
	countBundle.list->SetPipelineState(pipeline.Get());
	countBundle.list->SetGraphicsRootSignature(root.Get());
	const UINT bundleArgs[]{1,1};
	countBundle.list->SetGraphicsRoot32BitConstants(0, 2, bundleArgs, 0);
	countBundle.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	countBundle.list->DrawInstanced(0, 0, 0, 0);
	Check(countBundle.list->Close());
	std::ostringstream countIni;
	countIni << "global $draw=-1\nglobal $dispatch=-1\nglobal $postdraw=-1\nglobal $postdispatch=-1\n"
		"global $nested=-1\nglobal $present=-1\n[Present]\n$present=draw_number\n[PresetCountNested]\n$nested=2\n"
		"[ShaderOverrideCountDraw]\nhash=" << std::hex << DX12ModHashShaderBytecode(desc.PS.pShaderBytecode, desc.PS.BytecodeLength)
		<< "\npre run=CommandListCountPre\npre run=CustomShaderNestedCount\nhandling=skip\npost run=CommandListCountPost\n"
		"[CustomShaderNestedCount]\nvs=custom-vs.hlsl\nps=pre.hlsl\ncull=none\n"
		"if draw_number == 2 && dispatch_number == 1\npreset=CountNested\ndraw=3,0\nendif\n"
		"[ShaderOverrideCountDispatch]\nhash=" << DX12ModHashShaderBytecode(countDesc.CS.pShaderBytecode, countDesc.CS.BytecodeLength)
		<< "\npre run=CommandListCountPre\nhandling=skip\npost run=CommandListCountPost\n"
		"[CommandListCountPre]\n$draw=draw_number\n$dispatch=dispatch_number\n"
		"[CommandListCountPost]\npost $postdraw=draw_number\npost $postdispatch=dispatch_number\n";
	LoadPresentFixture(ini, countIni.str(), DX12ModLoadReason::UserReload);
	const auto expectCount = [&](List &game, unsigned draw, unsigned dispatch, const char *operation) {
		const auto preDraw = vm.Evaluate(L"$draw"), preDispatch = vm.Evaluate(L"$dispatch");
		const auto postDraw = vm.Evaluate(L"$postdraw"), postDispatch = vm.Evaluate(L"$postdispatch");
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(game.list.Get()));
		const auto recorded = DX12CommandListRuntime::GetCallNumbers(native);
		if (preDraw != draw || preDispatch != dispatch || postDraw != draw || postDispatch != dispatch)
			std::fprintf(stderr, "%s expected %u/%u, recording %g/%g, pre %g/%g, post %g/%g, nested %g\n", operation,
				draw, dispatch, recorded ? double(recorded->draw) : -1., recorded ? double(recorded->dispatch) : -1.,
				preDraw, preDispatch, postDraw, postDispatch, vm.Evaluate(L"$nested"));
		Require(preDraw == draw && preDispatch == dispatch && postDraw == draw && postDispatch == dispatch,
			"draw and dispatch command lists read their own object counters in both phases");
	};
	bindCountDraw(countA);
	countA.list->DrawIndexedInstanced(0, 0, 0, 0, 0);
	expectCount(countA, 2, 1, "A indexed draw after reload");
	bindCountDispatch(countB);
	countB.list->Dispatch(1, 0, 1);
	expectCount(countB, 0, 1, "B dispatch");
	const auto makeSignature = [&](ID3D12Device *owner, D3D12_INDIRECT_ARGUMENT_TYPE terminal, UINT stride) {
		const D3D12_INDIRECT_ARGUMENT_DESC argument{terminal};
		const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{stride, 1, &argument};
		ComPtr<ID3D12CommandSignature> signature;
		Check(owner->CreateCommandSignature(&signatureDesc, nullptr, IID_PPV_ARGS(&signature)));
		return signature;
	};
	auto drawSig = makeSignature(wrapped.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS));
	auto indexSig = makeSignature(wrapped.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
	auto dispatchSig = makeSignature(wrapped.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS));
	auto unknownSig = makeSignature(device, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS));
	const auto zeroArguments = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
	void *argumentBytes = nullptr;
	Check(zeroArguments->Map(0, nullptr, &argumentBytes));
	std::memset(argumentBytes, 0, 256);
	static_cast<UINT *>(argumentBytes)[61] = 2;
	zeroArguments->Unmap(0, nullptr);
	countA.list->ExecuteIndirect(drawSig.Get(), 4, zeroArguments.Get(), 0, zeroArguments.Get(), 240);
	countA.list->ExecuteIndirect(indexSig.Get(), 4, zeroArguments.Get(), 0, zeroArguments.Get(), 244);
	countA.list->ExecuteIndirect(unknownSig.Get(), 1, zeroArguments.Get(), 0, nullptr, 0);
	bindCountDispatch(countA);
	countA.list->ExecuteIndirect(dispatchSig.Get(), 0, zeroArguments.Get(), 0, nullptr, 0);
	countA.list->Dispatch(1, 1, 1);
	expectCount(countA, 4, 3, "A dispatch after indirect");
	bindCountDraw(countB);
	countB.list->ExecuteBundle(countBundle.list.Get());
	countB.list->ExecuteBundle(countBundle.list.Get());
	bindCountDraw(countB);
	countB.list->DrawInstanced(0, 0, 0, 0);
	expectCount(countB, 1, 1, "B draw after bundle");
	auto *bundleNative = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(countBundle.list.Get()));
	const auto bundleCounts = DX12CommandListRuntime::GetCallNumbers(bundleNative);
	Require(bundleCounts && bundleCounts->draw == 1 && bundleCounts->dispatch == 0,
		"executing the bundle twice retains the one draw recorded in that bundle object");
	Check(countA.list->Close());
	Check(countB.list->Close());
	for (unsigned replay = 0; replay < 2; ++replay) {
		ID3D12CommandList *batch[]{countA.list.Get(), countB.list.Get()};
		wrappedQueue->ExecuteCommandLists(2, batch);
		Drain(device, queue);
	}
	Check(chain->Present(0, 0));
	Drain(device, queue); // The flip still owns the back buffer after the submitted recordings have drained.
	Require(vm.Evaluate(L"$nested") == 2, "the submitted explicit custom draw observed its caller's count");
	Require(std::isnan(vm.Evaluate(L"$present")) && std::isnan(vm.Evaluate(L"dispatch_number")) &&
		!Vm::ReadStaticIniInteger(L"draw_number"), "list counters require a game recording context");
	Check(countA.allocator->Reset());
	Check(countA.list->Reset(countA.allocator.Get(), nullptr));
	countA.list->ClearState(nullptr);
	bindCountDraw(countA);
	countA.list->DrawInstanced(0, 0, 0, 0);
	expectCount(countA, 5, 3, "A draw after Reset and ClearState");
	Check(countA.list->Close());
	LoadPresentFixture(ini, "");
	for (const auto *name : {L"main.ini", L"custom-vs.hlsl", L"pre.hlsl", L"post.hlsl", L"line.hlsl", L"point.hlsl",
		L"strip.hlsl", L"coverage.hlsl", L"line-mode.hlsl", L"line-clear.hlsl", L"present-line.hlsl", L"outside-vs.hlsl", L"inclined.hlsl", L"green.hlsl", L"visible.ib", L"degenerate.ib", L"vertex-colors.hlsl",
		L"pixel-colors.hlsl", L"vertex-colors.buf", L"optional-names.ini", L"optional-spaces.ini", L"empty-colors.buf", L"abort-blue.hlsl"})
		std::filesystem::remove(dir / name);
	std::filesystem::remove(dir);
}

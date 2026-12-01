// Each stage reads its own b0. The pixel shader records all five values
// observed by the native patch pipeline, independently of the INI Store.
struct AuditStageStorePipeline {
	static constexpr std::array<const char *, 5> names{"vs", "hs", "ds", "gs", "ps"};
	static constexpr std::array<D3D12_SHADER_VISIBILITY, 5> visibility{D3D12_SHADER_VISIBILITY_VERTEX,
		D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL};
	static constexpr char source[] = R"(
		cbuffer StageData : register(b0) { float value; }
		RWByteAddressBuffer result : register(u0);
		struct Vertex { float4 p:SV_Position; float4 fields:COLOR; };
		struct Factors { float edges[3]:SV_TessFactor; float inside:SV_InsideTessFactor; };
		Vertex vs(uint i:SV_VertexID) {
			Vertex v; v.p=float4(i==1?3:-1,i==2?3:-1,0,1); v.fields=float4(value,0,0,0); return v;
		}
		Factors factors(InputPatch<Vertex,3> patch) {
			Factors f; f.edges[0]=f.edges[1]=f.edges[2]=f.inside=1; return f;
		}
		[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")]
		[outputcontrolpoints(3)] [patchconstantfunc("factors")]
		Vertex hs(InputPatch<Vertex,3> patch, uint id:SV_OutputControlPointID) {
			Vertex v=patch[id]; v.fields.y=value; return v;
		}
		[domain("tri")]
		Vertex ds(Factors f, float3 w:SV_DomainLocation, const OutputPatch<Vertex,3> patch) {
			Vertex v=patch[0]; v.p=w.x*patch[0].p+w.y*patch[1].p+w.z*patch[2].p; v.fields.z=value; return v;
		}
		[maxvertexcount(3)] void gs(triangle Vertex vertices[3], inout TriangleStream<Vertex> stream) {
			[unroll] for (uint i=0;i<3;++i) { Vertex v=vertices[i]; v.fields.w=value; stream.Append(v); }
		}
		void ps(Vertex v) { result.Store4(0,asuint(v.fields)); result.Store(16,asuint(value)); }
		void denied(Vertex v) {}
	)";
	std::array<ComPtr<ID3DBlob>, 5> shaders;
	ComPtr<ID3DBlob> deniedPixel;
	std::array<ComPtr<ID3D12RootSignature>, 3> root;
	std::array<ComPtr<ID3D12PipelineState>, 3> pipeline;

	static bool IsTable(UINT layout, UINT stage) {
		constexpr std::array<bool, 5> firstLayout{false, true, false, true, true};
		return firstLayout[stage] != (layout == 1);
	}

	static ComPtr<ID3DBlob> Compile(const char *entry, const std::string &profile) {
		ComPtr<ID3DBlob> program, errors;
		const auto hr = D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, entry, profile.c_str(),
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &program, &errors);
		if (FAILED(hr) && errors)
			fprintf(stderr, "%s\n", static_cast<const char *>(errors->GetBufferPointer()));
		Check(hr);
		return program;
	}

	explicit AuditStageStorePipeline(ID3D12Device *device) {
		for (UINT stage = 0; stage < shaders.size(); ++stage)
			shaders[stage] = Compile(names[stage], std::string(names[stage]) + "_5_0");
		deniedPixel = Compile("denied", "ps_5_0");
		const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0};
		for (UINT layout = 0; layout < root.size(); ++layout) {
			std::array<D3D12_ROOT_PARAMETER, 6> params{};
			const bool denied = layout == 2;
			for (UINT stage = 0; stage < shaders.size(); ++stage) {
				auto &param = params[stage];
				param.ShaderVisibility = denied ? D3D12_SHADER_VISIBILITY_ALL : visibility[stage];
				param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
				if (!denied && IsTable(layout, stage)) {
					param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
					param.DescriptorTable = {1, &range};
				}
			}
			params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
			const D3D12_ROOT_SIGNATURE_DESC desc{denied ? 1u : 6u, params.data(), 0, nullptr,
				denied ? D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS : D3D12_ROOT_SIGNATURE_FLAG_NONE};
			ComPtr<ID3DBlob> bytes;
			Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr));
			Check(device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(&root[layout])));
			D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
			Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_UNKNOWN, nullptr, nullptr, &pso);
			pso.pRootSignature = root[layout].Get();
			const auto code = [](ID3DBlob *blob) { return D3D12_SHADER_BYTECODE{blob->GetBufferPointer(), blob->GetBufferSize()}; };
			pso.VS = code(shaders[0].Get()); pso.HS = code(shaders[1].Get()); pso.DS = code(shaders[2].Get());
			pso.GS = code(shaders[3].Get()); pso.PS = code(denied ? deniedPixel.Get() : shaders[4].Get());
			pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
			pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			pso.NumRenderTargets = 0;
			Check(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline[layout])));
		}
	}
};

void TestGraphicsBufferStore(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini)
{
	using Values = std::array<float, 5>;
	const AuditStageStorePipeline shaders(wrapped);
	{
		std::ofstream config(ini);
		config << "[Constants]\nglobal $total=0\nglobal $missing=19\n";
		for (const auto *name : shaders.names)
			config << "global $" << name << "=0\n";
		config << "[CommandListReadStages]\n";
		for (const auto *name : shaders.names)
			config << "$" << name << "=-77\nstore=$" << name << ',' << name << "-cb0,0\n";
		config << "store=$missing,ps-cb13,0\n$total=$vs+$hs+$ds+$gs+$ps\n[ShaderOverrideStageStore]\nhash=" <<
			std::hex << DX12ModHashShaderBytecode(shaders.shaders[0]->GetBufferPointer(), shaders.shaders[0]->GetBufferSize()) <<
			"\nrun=CommandListReadStages\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load the graphics-stage Store operands");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto stride = wrapped->GetDescriptorHandleIncrementSize(heapDesc.Type);
	std::array<ComPtr<ID3D12Resource>, 6> buffers;
	const auto write = [](ID3D12Resource *buffer, UINT index, float value) {
		void *data = nullptr;
		const D3D12_RANGE noRead{}, written{index * sizeof(float), (index + 1) * sizeof(float)};
		Check(buffer->Map(0, &noRead, &data));
		static_cast<float *>(data)[index] = value;
		buffer->Unmap(0, &written);
	};
	const auto descriptor = [&](UINT slot, UINT buffer) {
		const D3D12_CONSTANT_BUFFER_VIEW_DESC view{buffers[buffer]->GetGPUVirtualAddress() + 256, 256};
		auto handle = heap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += slot * stride;
		wrapped->CreateConstantBufferView(&view, handle);
	};
	for (UINT i = 0; i < buffers.size(); ++i) {
		buffers[i] = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 512);
		write(buffers[i].Get(), 0, float(i + 1));
		write(buffers[i].Get(), 64, float(i + 101));
		descriptor(i, i);
	}
	D3D12_RESOURCE_DESC out = buffers[0]->GetDesc();
	out.Width = 4 * D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	out.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES local{};
	local.Type = D3D12_HEAP_TYPE_DEFAULT;
	ComPtr<ID3D12Resource> output;
	Check(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		nullptr, IID_PPV_ARGS(&output)));
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto bind = [&](List &commands, UINT layout, const std::array<UINT,5> &order) {
		auto *list = commands.list.Get();
		list->SetPipelineState(shaders.pipeline[layout].Get());
		list->SetGraphicsRootSignature(shaders.root[layout].Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
		const D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
		const D3D12_RECT scissor{0, 0, 1, 1};
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		list->SetDescriptorHeaps(1, heaps);
		for (UINT i = 0; i < (layout == 2 ? 1u : 5u); ++i) {
			if (layout != 2 && shaders.IsTable(layout, i)) {
				auto handle = heap->GetGPUDescriptorHandleForHeapStart();
				handle.ptr += order[i] * stride;
				list->SetGraphicsRootDescriptorTable(i, handle);
			} else {
				list->SetGraphicsRootConstantBufferView(i, buffers[order[i]]->GetGPUVirtualAddress() + 256);
			}
		}
	};
	const auto draw = [&](List &commands, int sample, const Values &expected) {
		if (sample >= 0)
			commands.list->SetGraphicsRootUnorderedAccessView(5, output->GetGPUVirtualAddress() + UINT(sample) * 256);
		commands.list->DrawInstanced(3, 1, 0, 0);
		float sum = 0;
		for (UINT i = 0; i < expected.size(); ++i) {
			const auto *name = shaders.names[i];
			const wchar_t var[]{L'$', wchar_t(name[0]), wchar_t(name[1]), 0};
			const auto value = MigotoCommandVmUtils::LookupVariable({}, var);
			if (value != expected[i])
				fprintf(stderr, "graphics Store sample %d %s: %g expected %g\n", sample, name, value, expected[i]);
			Require(value == expected[i], "Store selects the stage-specific b0 and reads from the underlying allocation");
			sum += expected[i];
		}
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$total") == sum && MigotoCommandVmUtils::LookupVariable({}, L"$missing") == 19,
			"the next INI expression sees all five current stage values and preserves an unbound slot");
	};
	const std::array<UINT,5> forward{0,1,2,3,4}, reverse{4,3,2,1,0};
	List first(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	bind(first, 0, forward);
	draw(first, 0, {1,2,3,4,5});
	// Only the physical field outside the GPU-visible CBV changes between draws.
	write(buffers[4].Get(), 0, 55);
	draw(first, 1, {1,2,3,4,55});
	bind(first, 1, reverse);
	draw(first, 2, {55,4,3,2,1});
	Check(first.list->Close());
	first.Submit(queue.Get());
	Drain(device, queue.Get());

	// After GPU completion it is also legal to change the GPU-visible field
	// and rewrite the descriptor that the preceding game draw used.
	write(buffers[0].Get(), 0, 21);
	write(buffers[0].Get(), 64, 121);
	descriptor(4, 5);
	List second(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	bind(second, 0, forward);
	draw(second, 3, {21,2,3,4,6});
	bind(second, 2, forward);
	draw(second, -1, {21,21,21,21,-77});
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, out.Width);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(second.list.Get()));
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	native->ResourceBarrier(1, &barrier);
	native->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, out.Width);
	Check(second.list->Close());
	second.Submit(queue.Get());
	Drain(device, queue.Get());
	const std::array<Values,4> expected{{{101,102,103,104,105}, {101,102,103,104,105},
		{105,104,103,102,101}, {121,102,103,104,106}}};
	void *data = nullptr;
	const D3D12_RANGE read{0, SIZE_T(out.Width)}, noWrite{};
	Check(readback->Map(0, &read, &data));
	for (UINT i = 0; i < expected.size(); ++i) {
		Values actual;
		std::memcpy(actual.data(), static_cast<const BYTE *>(data) + i * 256, sizeof(actual));
		if (actual != expected[i])
			fprintf(stderr, "GPU stage sample %u: %g %g %g %g %g\n", i, actual[0], actual[1], actual[2], actual[3], actual[4]);
		Require(actual == expected[i], "WARP executed each graphics shader with the same-stage b0 bound at draw time");
	}
	readback->Unmap(0, &noWrite);
	printf("PASS graphics CBV Store: five native stages at b0, four GPU samples\n");
}

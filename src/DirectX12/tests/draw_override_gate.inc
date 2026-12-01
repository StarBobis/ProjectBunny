void TestDrawOverrideGate(ID3D12Device *wrappedDevice, ID3D12PipelineState *pipeline,
	ID3D12RootSignature *graphicsRoot, ID3D12DescriptorHeap *heap, UINT64 psHash)
{
	const auto path = std::filesystem::current_path() /
		(L"draw-gate-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	List commands(wrappedDevice, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	const auto input = Buffer(wrappedDevice, D3D12_HEAP_TYPE_UPLOAD, 2048);
	const D3D12_VERTEX_BUFFER_VIEW vertex{input->GetGPUVirtualAddress(), 2048, 16};
	const UINT vertexHash = DX12HashIaBufferContentView(vertex.BufferLocation, vertex.SizeInBytes, vertex.StrideInBytes, 0, 7);
	Require(vertexHash && vertexHash != 0x01234567, "configured vertex resource hash");
	const D3D12_INDEX_BUFFER_VIEW index{input->GetGPUVirtualAddress(), 128, DXGI_FORMAT_R16_UINT};
	const UINT indexHash = DX12HashIaBufferContentView(index.BufferLocation, index.SizeInBytes, 0, index.Format, 0);
	Require(indexHash, "configured index resource hash");
	auto load = [&](const char *slots, UINT hash, bool invalid = false, const char *predicate = "match_instance_count=2", const char *dimensions = nullptr) {
		std::ofstream ini(path);
		if (slots)
			ini << "[Rendering]\ndraw_has_override_slots=" << slots << "\n";
		ini << "[Constants]\nglobal $gate_outside=draw_has_override\n"
			"[ShaderOverrideGate]\nhash=" << std::hex << psHash << "\nrun=CommandListGate\npost=CommandListAfterGate\n"
			"[CommandListGate]\n$gate_pre=draw_has_override\nif draw_has_override\n$gate_visits=$gate_visits+1\nendif\n"
			"[CommandListAfterGate]\n$gate_post=draw_has_override\n";
		if (hash || dimensions) {
			ini << "[TextureOverrideCandidate]\n";
			if (hash)
				ini << "hash=" << std::setw(8) << std::setfill('0') << hash << "\n";
			if (dimensions)
				ini << dimensions << "\n";
			ini << predicate << "\n";
		}
		ini.close();
		bool warning = false;
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, &warning) && (!invalid || warning), "load draw gate configuration");
		std::filesystem::remove(path);
		DX12ModRefreshRuntimeStateAfterReload();
		commands.list->SetPipelineState(pipeline);
		commands.list->SetGraphicsRootSignature(graphicsRoot);
		commands.list->SetDescriptorHeaps(1, &heap);
		commands.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$gate_outside") == 1, "Constants draw gate defaults open");
	};
	unsigned drawNumber = 0;
	auto draw = [&](UINT instances, bool expected, bool clearVertex = false) {
		const auto value = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
		const auto visits = value(L"$gate_visits");
		++drawNumber;
		auto callbacks = RecordingDrawCallbacks();
		if (clearVertex) {
			callbacks.drawInstanced = [](ID3D12GraphicsCommandList *list, UINT, UINT, UINT, UINT) {
				D3D12_VERTEX_BUFFER_VIEW empty{};
				list->IASetVertexBuffers(7, 1, &empty);
				DX12CommandListRuntime::RememberVertexBuffers(list, 7, 1, &empty);
			};
		}
		DX12WrapperRuntimeUtils::DrawInstanced(native, state, 3, instances, 0, 0, callbacks.drawInstanced,
			DX12HotPathState::SourceState::Capture().BuildHookWorkFlags());
		const bool correct = value(L"$gate_pre") == expected && value(L"$gate_post") == expected &&
			value(L"$gate_visits") == visits + expected;
		if (!correct)
			fprintf(stderr, "draw gate %u: expected %d, pre %.0f, post %.0f, visits %.0f -> %.0f\n",
				drawNumber, expected, value(L"$gate_pre"), value(L"$gate_post"), visits, value(L"$gate_visits"));
		Require(correct, "draw gate predicate, nested branch and post agree");
	};

	load(nullptr, 0);
	draw(1, true);
	load("vb[6:8] ps-t3 vb32", 0, true);
	draw(1, true);
	load("vb[6:8] VB7", vertexHash);
	draw(2, false);
	commands.list->IASetVertexBuffers(7, 1, &vertex);
	draw(1, false);
	draw(2, true, true);
	draw(2, false);
	load("vb7\ntrack_region_hashes=true", 0x01234567);
	draw(2, false);
	commands.list->IASetVertexBuffers(7, 1, &vertex);
	draw(3, true); // DX11 lets the later region matcher decide even when whole-resource and draw checks miss.
	load("ib", indexHash);
	commands.list->IASetIndexBuffer(&index);
	draw(2, true);
	commands.list->IASetIndexBuffer(nullptr);
	draw(2, false);
	load("vs-t3 ps-t[4:6]", 0x01234567);
	draw(2, false);
	load("CS-t3 PS-t[2:4]", 0x01234567);
	draw(2, true);
	draw(3, false);
	load("cs-t3", 0x01234567);
	draw(2, false);
	D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {1, &range};
	D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> computeRoot;
	Check(wrappedDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&computeRoot)));
	commands.list->SetComputeRootSignature(computeRoot.Get());
	commands.list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	draw(2, true);
	load("ps-t3", 0x01234567, false, "match_index_count=0");
	draw(1, true);
	load("ps-t3", 0, false, "match_instance_count=2", "match_width=1\nmatch_height=1");
	draw(2, true);
	draw(1, false);
	load("ps-t3", 0, false, "match_instance_count=2", "match_width=2");
	draw(2, false);
	load("ps-t3", 0);
	draw(2, false);
	bool window = false;
	Require(!MigotoCommandVmUtils::ValidKeyCondition(L"draw_has_override", {}, window),
		"draw gate is only valid within command lists");
	auto dispatch = MigotoCommandVmUtils::State{};
	dispatch.call.type = DrawCall::Dispatch;
	Require(MigotoCommandVmUtils::LookupVariable(dispatch.Context(), L"draw_has_override") == 1,
		"ordinary dispatch does not run a graphics check");
	Check(commands.list->Close());
}

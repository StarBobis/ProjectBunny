void TestFixedIndexedReplay(ID3D12Device *device)
{
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapped = native.list;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer), "wrap fixed draw list");
	wrapped.Attach(static_cast<ID3D12GraphicsCommandList *>(pointer));
	auto *list = native.list.Get();
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	Require(state != nullptr, "tracked fixed draw list");
	const auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 1024);
	void *data = nullptr;
	const D3D12_RANGE noRead{};
	Check(upload->Map(0, &noRead, &data));
	memset(data, 0, 1024);
	upload->Unmap(0, nullptr);
	const auto address = upload->GetGPUVirtualAddress();
	const D3D12_INDEX_BUFFER_VIEW ib{address, 64, DXGI_FORMAT_R16_UINT};
	const D3D12_VERTEX_BUFFER_VIEW vb{address + 128, 128, 16};
	const auto original = DX12IaDrawInvocation::ForDrawIndexedInstanced(6, 2, 0, 0, 5);
	auto callbacks = RecordingDrawCallbacks();
	static UINT records;
	callbacks.recordReplacementDraw = [](bool indexed) {
		Require(indexed && DX12IaReplacementDrawScope::IsExecuting(), "record inside indexed replacement");
		++records;
	};
	callbacks.setIndexBuffer = [](ID3D12GraphicsCommandList *cmd, const D3D12_INDEX_BUFFER_VIEW *view) {
		cmd->IASetIndexBuffer(view);
	};
	static UINT pairWrites;
	static D3D12_VERTEX_BUFFER_VIEW applied[2], restored[2];
	callbacks.setVertexBuffers = [](ID3D12GraphicsCommandList *cmd, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW *views) {
		if (start == 1 && count == 2)
			std::copy_n(views, 2, pairWrites++ ? restored : applied);
		cmd->IASetVertexBuffers(start, count, views);
	};
	DX12ModIaReplacement r;
	r.skip = true;
	r.hasIndexBuffer = true;
	r.indexBuffer = {address + 256, 64, DXGI_FORMAT_R32_UINT};
	r.draws.resize(3);
	for (UINT i = 0; i < 3; ++i) {
		auto &d = r.draws[i];
		d.indexed = true;
		d.count = 3;
		d.start = i * 3;
		d.baseVertex = -1;
	}
	r.draws[1].explicitInstances = true;
	r.draws[1].instanceCount = 7;
	r.draws[1].firstInstance = 9;
	const auto fast = [&] {
		return DX12IaReplacementExecutor::TryExecuteFixedIndexed(list, original, r, *state, callbacks);
	};
	using Draws = decltype(recordedDraws);
	{
		Bunny::IniDocument off;
		Require(off.Parse(L"[DX12Gates]\nmod_draw_fixed_indexed=0\n"), "parse fixed replay gate");
		DX12StageGates::Configure(off, false, true);
		DX12HotPathState::Update();
		recordedDraws.clear();
		Require(DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawApply) &&
			!fast() && !records && recordedDraws.empty(), "opt out without disabling replacement draws");
		Require(DX12IaReplacementExecutor::ApplyAndExecute(list, original, {}, &r, *state, callbacks) &&
			records == 3 && recordedDraws.size() == 3, "generic replay remains available");
		DX12StageGates::Configure(Bunny::IniDocument{}, false, true);
		DX12HotPathState::Update();
		Require(DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawFixedIndexed), "default replay gate");
	}
	for (bool replaceVb : {false, true}) {
		if (replaceVb)
			r.vertexBuffers.push_back({address + 512, 128, 32});
		for (bool bound : {true, false}) {
			const D3D12_VERTEX_BUFFER_VIEW empty{};
			const auto &expectedVb = bound ? vb : empty;
			DX12IaReplacementBindingExecutor bindings(list, callbacks);
			bindings.SetVertices(0, 1, &expectedVb);
			bindings.SetIndex(bound ? &ib : nullptr);
			const auto replay = [&](bool specialized) {
				const auto depth = state->depthWriteVersion;
				recordedDraws.clear();
				records = 0;
				Require(specialized ? fast() :
					DX12IaReplacementExecutor::ApplyAndExecute(list, original, {}, &r, *state, callbacks),
					"execute fixed replay");
				Require(records == 3 && state->depthWriteVersion == depth + 3 &&
					!DX12IaReplacementDrawScope::IsExecuting(), "account for every segment");
				Require(state->ia.hasIndexBuffer == bound && state->ia.hasVertexBuffer[0] &&
					(!bound || !memcmp(&state->ia.indexBuffer, &ib, sizeof(ib))) &&
					!memcmp(&state->ia.vertexBuffers[0], &expectedVb, sizeof(vb)), "restore original IA views");
				return recordedDraws;
			};
			const auto reference = replay(false);
			Require(replay(true) == reference && reference == Draws{{1,3,2,0,-1,5}, {1,3,7,3,-1,9}, {1,3,2,6,-1,5}},
				"fixed segments preserve order, signed base and explicit or inherited instances");
		}
	}
	// A late unsupported operation must reject the entire sequence before binding.
	const auto reject = [&] {
		records = 0;
		Require(!fast() && !records && !state->ia.hasIndexBuffer && !state->ia.vertexBuffers[0].BufferLocation,
			"fall back without partial replay");
	};
	auto &last = r.draws.back();
	last.autoCount = true; reject(); last.autoCount = false;
	last.fromCaller = true; reject(); last.fromCaller = false;
	last.orderedSrvPatches = std::make_shared<std::vector<DX12ModIaReplacement::DrawSrvTablePatch>>();
	reject();
	last.orderedSrvPatches.reset();
	last.scissorEnable = false; reject(); last.scissorEnable.reset();
	last.beforeOriginal = true; reject(); last.beforeOriginal = false;
	r.vertexBufferStartSlot = 1; reject(); r.vertexBufferStartSlot = 0;
	r.nullVertexBufferMask = 1; reject(); r.nullVertexBufferMask = 0;
	r.postCommandLists.emplace_back(L"CommandListPost"); reject(); r.postCommandLists.clear();
	r.hasPerDrawIaOverride = true; reject(); r.hasPerDrawIaOverride = false;
	{
		DX12HuntActiveMarkingScope skip(DX12HuntMarkingMode::Skip, nullptr);
		Require(!DX12HuntActiveMarkingScope::Active() && DX12HuntActiveMarkingScope::IsSkippingDraw(),
			"hunt skip is distinct from a marking PSO");
		reject();
		static UINT dispatches;
		dispatches = 0;
		callbacks.dispatch = [](ID3D12GraphicsCommandList *, UINT x, UINT y, UINT z) {
			Require(DX12IaReplacementDrawScope::IsExecuting() && x == 1 && y == 2 && z == 3,
				"dispatch retains replacement scope during hunt skip");
			++dispatches;
		};
		r.dispatches.push_back({1, 2, 3});
		const auto depth = state->depthWriteVersion;
		recordedDraws.clear();
		Require(DX12IaReplacementExecutor::ApplyAndExecute(list, original, {}, &r, *state, callbacks) &&
			dispatches == 1 && !records && recordedDraws.empty() && state->depthWriteVersion == depth,
			"hunt skip preserves dispatch without drawing or recording depth writes");
		r.dispatches.clear();
	}
	Require(fast(), "resume fixed replay outside the hunt skip scope");
	r.vertexBuffers.push_back(vb); reject();
	r.vertexBufferStartSlot = 1;
	r.vertexBuffers[0] = {}; reject();
	r.vertexBuffers = {vb, {}, vb}; reject();
	r.vertexBuffers = {vb, vb};
	r.drawSrvPatches.emplace_back(); reject(); r.drawSrvPatches.clear();
	r.dispatches.push_back({1, 1, 1}); reject(); r.dispatches.clear();
	r.uavIaBarriers.emplace_back(); reject(); r.uavIaBarriers.clear();

	// Exercise cold and warm results of the real matcher on both sides of a reload.
	const auto root = CreateAuditFixtureDirectory(L"fixed-ib-", "create fixed IB fixture");
	const auto path = root / L"main.ini";
	const auto pipeline = MakeVertexIdAuditPipeline(device);
	wrapped->SetGraphicsRootSignature(Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device));
	DX12IaReplacementBindingExecutor(list, callbacks).SetIndex(&ib);
	const auto hash = DX12CommandListRuntime::GetOrBuildCachedIndexViewHash(&state->ia);
	for (unsigned mode = 0; mode < 4; ++mode) {
		std::ofstream ini(path);
		ini << "[Constants]\nglobal $active=0\n"
			"[ResourceIndices]\ntype=Buffer\nformat=R16_UINT\ndata=000001000200000001000200\n"
			"[ResourceVertices]\ntype=Buffer\nstride=4\ndata=010000000200000003000000\n"
			"[ResourceBlend]\ntype=Buffer\nstride=8\ndata=010000000200000003000000040000000500000006000000\n"
			"[TextureOverrideFixed]\nhash=" << std::hex << hash <<
			"\nmatch_indexed_draw=1\nmatch_first_index=0\nmatch_index_count=6\nmatch_instance_count=2\n"
			"handling=skip\n";
		if (mode == 2)
			ini << "vb0=ResourceVertices\n";
		if (mode == 3)
			ini << "$active=1\nvb1=ResourceVertices\nvb2=ResourceBlend\n";
		if (mode)
			ini << "ib=ResourceIndices\n";
		ini << "drawindexed=3,0,0\ndrawindexed=3,3,0\n";
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load independent indexed rule");
		DX12ModRefreshRuntimeStateAfterReload();
		wrapped->SetPipelineState(pipeline.Get());
		for (unsigned pass = 0; pass < (mode == 3 ? 4u : 3u); ++pass) {
			const D3D12_VERTEX_BUFFER_VIEW views[]{vb, {address + 512, 128, 32}};
			if (mode == 3) {
				for (UINT i = 0; i < 2; ++i) {
					const bool bound = (pass & (1u << i)) != 0;
					const D3D12_VERTEX_BUFFER_VIEW empty{};
					DX12CommandListRuntime::RememberVertexBuffers(list, 1 + i, 1, bound ? &views[i] : nullptr);
					list->IASetVertexBuffers(1 + i, 1, bound ? &views[i] : &empty);
				}
				MigotoCommandVmUtils::SetGlobal(L"$active", 0);
			}
			DX12ModIaReplacement *prepared = nullptr;
			auto call = original.Parameters();
			call.InstanceCount = 3;
			Require(!DX12ModPrepareIndependentIndexedDraw(list, *state, call, prepared), "reject adjacent instance count");
			Require(DX12ModPrepareIndependentIndexedDraw(list, *state, original.Parameters(), prepared) &&
				prepared && prepared->hasIndexBuffer == (mode != 0) && prepared->vertexBuffers.size() == (mode > 1 ? mode - 1 : 0),
				"match independent indexed rule in current generation");
			if (mode == 3)
				Require(prepared->vertexBufferStartSlot == 1 && prepared->vertexBuffers[0].StrideInBytes == 4 &&
					prepared->vertexBuffers[1].StrideInBytes == 8 && MigotoCommandVmUtils::State{}.Evaluate(L"$active") == 1,
					"preserve the compact VB1/VB2 pair and the independent global write");
			recordedDraws.clear();
			pairWrites = 0;
			Require(DX12IaReplacementExecutor::TryExecuteFixedIndexed(list, original, *prepared, *state, callbacks) &&
				recordedDraws == Draws{{1,3,2,0,0,5}, {1,3,2,3,0,5}}, "replay prepared fixed segments");
			if (mode == 3) {
				Require(pairWrites == 2 && !memcmp(applied, prepared->vertexBuffers.data(), sizeof(applied)),
					"bind and restore the two adjacent views in one call each");
				for (UINT i = 0; i < 2; ++i) {
					const bool bound = (pass & (1u << i)) != 0;
					const auto &view = state->ia.vertexBuffers[1 + i];
					Require(!memcmp(&restored[i], &view, sizeof(view)) && state->ia.hasVertexBuffer[1 + i] &&
						(bound ? !memcmp(&view, &views[i], sizeof(view)) : !view.BufferLocation),
						"restore each previously bound or absent vertex slot");
				}
			}
			DX12ModReleaseIndependentDrawTransientRefs();
		}
		records = 0;
		recordedDraws.clear();
		if (mode == 3)
			MigotoCommandVmUtils::SetGlobal(L"$active", 0);
		const auto depth = state->depthWriteVersion;
		{
			DX12HuntActiveMarkingScope skip(DX12HuntMarkingMode::Skip, nullptr);
			DX12DrawHookFlow::Execute(list, original, state, callbacks);
			Require(!records && recordedDraws.empty() && state->depthWriteVersion == depth &&
				state->ia.indexBuffer.BufferLocation == ib.BufferLocation && !state->ia.vertexBuffers[0].BufferLocation,
				"skip a matched independent draw without exposing replacement IA");
			if (mode == 3)
				Require(MigotoCommandVmUtils::State{}.Evaluate(L"$active") == 1, "hunt skip keeps the global write");
		}
		DX12DrawHookFlow::Execute(list, original, state, callbacks);
		Require(records == 2 && state->depthWriteVersion == depth + 2 &&
			recordedDraws == Draws{{1,3,2,0,0,5}, {1,3,2,3,0,5}}, "resume matched draws and callbacks after skip");
	}
	// Generic replay restores missing slots as explicitly bound zero views.
	// This is observable even when the first draw produced identical pixels.
	{
		std::ofstream ini(path);
		ini << "[TextureOverrideZeroView]\nhash=" << std::hex << hash <<
			"\nmatch_indexed_draw=1\nmatch_first_index=0\nmatch_index_count=6\n"
			"match_vb1_hash=00000000\nhandling=skip\ndrawindexed=3,0,0\n";
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load zero view rule");
		DX12ModRefreshRuntimeStateAfterReload();
		wrapped->SetPipelineState(pipeline.Get());
		for (bool specialized : {false, true}) {
			const D3D12_VERTEX_BUFFER_VIEW empty[2]{};
			DX12CommandListRuntime::RememberVertexBuffers(list, 1, 2, nullptr);
			list->IASetVertexBuffers(1, 2, empty);
			DX12ModIaReplacement *next = nullptr;
			Require(!DX12ModPrepareIndependentIndexedDraw(list, *state, original.Parameters(), next),
				"a missing VB1 cannot match");
			Require(specialized ? fast() :
				DX12IaReplacementExecutor::ApplyAndExecute(list, original, {}, &r, *state, callbacks),
				"replay with two absent vertex buffers");
			Require(DX12ModPrepareIndependentIndexedDraw(list, *state, original.Parameters(), next) &&
				next && next->draws.size() == 1 && next->draws.front().count == 3,
				"subsequent zero view match agrees with generic replay");
			DX12ModReleaseIndependentDrawTransientRefs();
		}
	}
	std::filesystem::remove_all(root);
	Check(wrapped->Close());
	puts("PASS fixed indexed replay: 13 hits and misses, VB1/VB2 masks, global write, late fallback, hunt skip/dispatch and resume");
}

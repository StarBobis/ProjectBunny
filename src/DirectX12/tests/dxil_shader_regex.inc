enum class DxilCachePass { None, Write, Read };

void TestDxilRegexReplacement(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &ini,
	DxilCachePass cachePass = DxilCachePass::None, bool structured = false)
{
	const auto cacheDirectory = ini.parent_path() / (structured ? L"structured-cache" : L"cache");
	std::string diagnostics;
	const auto code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(structured ?
		"RWStructuredBuffer<uint> output : register(u0); [RootSignature(\"UAV(u0)\")] "
		"[numthreads(1,1,1)] void main(){output[1]=17;}" :
		"RWByteAddressBuffer output : register(u0); [RootSignature(\"UAV(u0)\")] "
		"[numthreads(1,1,1)] void main(){output.Store(0,17);}", (ini.parent_path() / L"write.hlsl").wstring(),
		"cs_6_0", diagnostics);
	Require(bool(code), diagnostics.c_str());
	constexpr std::string_view privateData = "game metadata";
	ComPtr<IDxcUtils> utils;
	Check(DX12DxilToolFactory()(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
	ComPtr<IDxcValidator> validator;
	Check(DX12DxilToolFactory(true)(CLSID_DxcValidator, IID_PPV_ARGS(&validator)));
	const auto tagAndSign = [&](const auto &shader) {
		ComPtr<ID3DBlob> tagged;
		Check(D3DSetBlobPart(shader.data, shader.size, D3D_BLOB_PRIVATE_DATA, 0, privateData.data(), privateData.size(), &tagged));
		ComPtr<IDxcBlobEncoding> copy;
		Check(utils->CreateBlob(tagged->GetBufferPointer(), static_cast<UINT32>(tagged->GetBufferSize()), DXC_CP_ACP, &copy));
		ComPtr<IDxcOperationResult> validation;
		Check(validator->Validate(copy.Get(), DxcValidatorFlags_Default, &validation));
		HRESULT status;
		Check(validation->GetStatus(&status));
		Check(status);
		ComPtr<IDxcBlob> result;
		Check(validation->GetResult(&result));
		return result;
	};
	const auto game = tagAndSign(code);
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, game->GetBufferPointer(), game->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {game->GetBufferPointer(), game->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	auto *native = DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get());
	const auto rb = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	const auto sentinel = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT));
	Write(sentinel.Get(), 0xdeadbeef);
	auto bufferDesc = rb->GetDesc();
	const UINT writeOffset = structured ? sizeof(UINT) : 0;
	const auto secondCoordinate = structured ? "0" : "undef";
	if (structured)
		bufferDesc.Width = 4 * sizeof(UINT); // Also contain an erroneous write at stride 8.
	bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	ComPtr<ID3D12Resource> output;
	Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&output)));
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	const auto partBytes = [&](const void *data, size_t size, UINT32 kind) {
		DxcBuffer container{data, size, DXC_CP_ACP};
		void *part = nullptr;
		UINT32 length = 0;
		Check(utils->GetDxilContainerPart(&container, kind, &part, &length));
		Require(part && length, "DXIL retains a nonempty game container part");
		return std::string(static_cast<const char *>(part), length);
	};
	const auto expectedRoot = partBytes(code.data, code.size, DXC_PART_ROOT_SIGNATURE);
	const auto indirect = DX12IndirectCommand::CreateSignature(wrapped, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,
		sizeof(D3D12_DISPATCH_ARGUMENTS));
	Require(bool(indirect), "create a compute signature for linked DXIL regex commands");
	const auto noWork = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DISPATCH_ARGUMENTS));
	const auto dispatch = [&](const char *pattern, const char *replacement, UINT expected, bool edited,
		const std::string &extraRules = {}, std::string_view temps = {}, bool verifyIndirect = false) {
		const auto expect = [&](bool passed, const char *message) {
			if (!passed)
				Require(false, (std::string(message) + " [" + pattern + " -> " +
					(replacement ? replacement : "declarations only") + "]").c_str());
		};
		{
			std::ofstream file(ini);
			if (cachePass != DxilCachePass::None)
				file << "[Rendering]\ncache_directory=" << cacheDirectory.string() << "\ncache_shaders=1\n";
			file << "[Constants]\nglobal $edited=0\nglobal $original=0\nglobal $changed=0\nglobal $which=0\nglobal $declared=0\n"
				"[ShaderRegexAEdit]\nshader_model=cs_6_0\nfilter_index=9\n$edited=$edited+1\n";
			if (!temps.empty())
				file << "temps=" << temps << "\n";
			file << "[ShaderRegexAEdit.Pattern]\n" << pattern << "\n";
			if (replacement)
				file << "[ShaderRegexAEdit.Pattern.Replace]\n" << replacement << "\n";
			file << extraRules << "[ShaderRegexBOriginal]\nshader_model=cs_6_0\ntemps=unused\nfilter_index=3\n$original=$original+1\n$which=cs\n[ShaderRegexBOriginal.Pattern]\n"
				"i32 " << secondCoordinate << ", i32 17, i32 undef\n"
				"[ShaderRegexCChanged]\nshader_model=cs_6_0\n$changed=$changed+1\n$which=cs\n[ShaderRegexCChanged.Pattern]\n"
				"i32 " << secondCoordinate << ", i32 (?:53|%modValue), i32 undef\n";
		}
		DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
		List recording(wrapped, D3D12_COMMAND_LIST_TYPE_COMPUTE);
		recording.list->CopyBufferRegion(output.Get(), writeOffset, sentinel.Get(), 0, sizeof(UINT));
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->SetComputeRootSignature(root.Get());
		recording.list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
		recording.list->SetPipelineState(pipeline.Get());
		const auto selected = DX12ModGetReplacementPipelineState(native);
		expect(bool(selected) == edited, "the bound compute PSO reflects DXIL acceptance or rollback");
		if (edited) {
			const auto &stage = selected->shaders.back();
			Require(stage && stage->FromRegex() &&
				partBytes(stage->bytes.data(), stage->bytes.size(), DXC_PART_ROOT_SIGNATURE) == expectedRoot &&
				partBytes(stage->bytes.data(), stage->bytes.size(), DXC_PART_PRIVATE_DATA) == privateData,
				"validated DXIL preserves the exact embedded root signature and private application bytes");
		}
		MigotoCommandVmUtils::State vm;
		const auto previous = vm.Evaluate(L"$edited"), original = vm.Evaluate(L"$original"), patch = vm.Evaluate(L"$changed");
		const auto declared = vm.Evaluate(L"$declared");
		recording.list->Dispatch(1, 1, 1);
		expect(vm.Evaluate(L"$edited") == previous + edited && vm.Evaluate(L"$changed") == patch + edited &&
			vm.Evaluate(L"$original") == original + !edited && vm.Evaluate(L"$which") == (edited ? 9 : 3),
			"linked commands and filter_index follow the accepted instruction text");
		if (verifyIndirect) {
			MigotoCommandVmUtils::SetGlobal(L"$which", -1);
			recording.list->ExecuteIndirect(indirect.Get(), 0, noWork.Get(), 0, nullptr, 0);
			expect(vm.Evaluate(L"$edited") == previous + 2 * edited && vm.Evaluate(L"$changed") == patch + 2 * edited &&
				vm.Evaluate(L"$original") == original + 2 * !edited && vm.Evaluate(L"$which") == (edited ? 9 : 3),
				"indirect regex commands follow the accepted or rolled back DXIL pipeline");
		}
		barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->CopyBufferRegion(rb.Get(), 0, output.Get(), writeOffset, sizeof(UINT));
		barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
		recording.list->ResourceBarrier(1, &barrier);
		Check(recording.list->Close());
		ID3D12CommandList *batch[]{DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get())};
		// Replay each accepted patch with the same PSO and no F10. Each run resets the UAV to its sentinel.
		const UINT executions = edited ? 2u : 1u;
		for (UINT i = 0; i < executions; ++i) {
			queue->ExecuteCommandLists(1, batch);
			Drain(device, queue.Get());
			void *mapped = nullptr;
			Check(rb->Map(0, nullptr, &mapped));
			const auto value = *static_cast<const UINT *>(mapped);
			rb->Unmap(0, nullptr);
			expect(value == expected, "each SM6 dispatch writes the expected value into the GPU UAV");
		}
		const auto declarationRuns = vm.Evaluate(L"$declared") - declared;
		expect(declarationRuns == 0 || declarationRuns == 1, "a declaration command runs at most once per recording");
		return declarationRuns == 1;
	};
	constexpr auto constant = "(i32 undef, i32 )17(, i32 undef)";
	constexpr auto element = "(i32 0, i32 )17(, i32 undef)";
	const std::string metadataGroup = "[ShaderRegex0Stride]\nshader_model=cs_6_0\n$declared=$declared+1\n"
		"[ShaderRegex0Stride.Pattern]\n";
	const auto badStride = metadataGroup + "!\\{i32 1, i32 4\\}\n"
		"[ShaderRegex0Stride.Pattern.Replace]\n!{i32 1, i32 8}\n";
	constexpr auto store = R"(^([ \t]*call void @dx\.op\.bufferStore[^\n]*?i32 undef, i32 )17(, i32 undef))";
	const std::string declaredStore = std::string(R"((?=[\s\S]*^declare i32 @dx\.op\.binary\.i32\())") + store;
	constexpr auto useMaximum = R"(%modValue = call i32 @dx.op.binary.i32(i32 39, i32 17, i32 53)\n${1}%modValue${2})";
	const std::string maximum = "declare i32 @dx.op.binary.i32(i32, i32, i32) nounwind readnone\n";
	const std::string sameGroup = "[ShaderRegexAEdit.InsertDeclarations]\n";
	const std::string firstGroup = "[ShaderRegex0Declaration]\nshader_model=cs_6_0\n$declared=$declared+1\n"
		"[ShaderRegex0Declaration.Pattern]\n^define void @main\n[ShaderRegex0Declaration.InsertDeclarations]\n";
	const std::string inner = "%ModInner = type { i32, i32 }\n";
	const std::string outer = "%\"Mod=Outer\" = type { %ModInner }\n";
	const std::string localDecl = "@modLocal = internal global i32 11, align 4\n";
	const std::string table = "@modTable = internal unnamed_addr constant [3 x i32] [i32 11, i32 53, i32 71], align 4\n";
	const std::string otherTable = "@modTable = internal unnamed_addr constant [3 x i32] [i32 11, i32 71, i32 53], align 4\n";
	constexpr auto lookup =
		R"(%cell = getelementptr inbounds [3 x i32], [3 x i32]* @modTable, i32 0, i32 1\n)"
		R"(%modValue = load i32, i32* %cell, align 4\n${1}%modValue${2})";
	constexpr auto typedMaximum =
		R"(%modSlot = alloca %"Mod=Outer", align 4\n)"
		R"(%modField = getelementptr inbounds %"Mod=Outer", %"Mod=Outer"* %modSlot, i32 0, i32 0, i32 1\n)"
		R"(%modResult = call i32 @dx.op.binary.i32(i32 39, i32 17, i32 53)\n)"
		R"(store i32 %modResult, i32* %modField, align 4\n%modValue = load i32, i32* %modField, align 4\n${1}%modValue${2})";
	if (cachePass != DxilCachePass::None) {
		const auto *data = static_cast<const uint8_t *>(game->GetBufferPointer());
		const std::span<const uint8_t> input(data, game->GetBufferSize());
		const auto hash = DX12ModHashShaderBytecode(input.data(), input.size());
		wchar_t filename[64];
		swprintf_s(filename, L"%016llx-cs_dx12_regex.dat", hash);
		const auto path = cacheDirectory / filename;
		const auto stamp = [&] {
			std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - std::chrono::hours(48));
			return std::filesystem::last_write_time(path);
		};
		std::string cachedMaximum = typedMaximum;
		cachedMaximum.replace(cachedMaximum.find("i32 53"), 6, "i32 %modLimit");
		cachedMaximum.insert(0,
			R"(%seed = load i32, i32* @modLocal, align 4\n%step = load i32, i32* @modStep, align 4\n)"
			R"(%next = add i32 %seed, %step\nstore i32 %next, i32* @modLocal, align 4\n)"
			R"(%modLimit = load i32, i32* @modLocal, align 4\n)");
		const auto result = cachedMaximum.find("%modResult");
		cachedMaximum.replace(cachedMaximum.rfind("%modResult"), 10, "${result}");
		cachedMaximum.replace(result, 10, "$result");
		const auto valid = [&](UINT seed = 11, UINT step = 42) {
			if (structured) {
				dispatch(element, "${1}53${2}", 53, true, {}, {}, true);
				return;
			}
			const auto declarations = firstGroup + maximum + inner +
				"@modLocal = internal addrspace(0) global i32 " + std::to_string(seed) + ", align 4\n" +
				"@modStep = internal addrspace(0) constant i32 " + std::to_string(step) + ", align 4\n";
			Require(dispatch(declaredStore.c_str(), cachedMaximum.c_str(), seed + step, true,
				declarations + sameGroup + outer, "result"), "the cached declaration group links exactly once at recording");
		};
		if (cachePass == DxilCachePass::Write) {
			Require(!std::filesystem::exists(path), "first process starts with an empty cache");
			valid();
			Require(std::filesystem::file_size(path) > game->GetBufferSize() / 2, "persist the validated CS replacement");
			stamp();
			return;
		}
		const auto firstProcessStamp = std::filesystem::last_write_time(path);
		Require(firstProcessStamp < std::filesystem::file_time_type::clock::now() - std::chrono::hours(24),
			"second process sees the first process's record");
		valid();
		Require(std::filesystem::last_write_time(path) == firstProcessStamp, "second process reuses the signed patch");
		if (structured)
			Require(!dispatch(element, "${1}53${2}", 17, false, badStride, {}, true),
				"an incompatible stride unlinks the metadata edit even during indirect recording");
		else
			dispatch(constant, "invalid LLVM IR", 17, false);
		Require(std::filesystem::last_write_time(path) == firstProcessStamp, "invalid F10 configuration leaves the old record intact");
		valid();
		Require(std::filesystem::last_write_time(path) == firstProcessStamp, "restoring the original rules reuses their record");
		std::ofstream(path, std::ios::binary | std::ios::trunc).put('x');
		valid();
		Require(std::filesystem::file_size(path) > game->GetBufferSize() / 2, "truncated cache is rebuilt on F10");

		Bunny::IniDocument doc;
		Require(doc.LoadFromFile(ini.c_str()), "load the exact active cache configuration");
		const auto cache = DX12ShaderRegexCache::FromIni(doc, true, false);
		const auto key = cache->Key(DX12DxilDisassemblerVersion(), input);
		Require(key.has_value(), "identify the original shader, rules and actual toolchain pair");
		std::vector<uint32_t> eligible, gameEligible;
		for (const auto &[name, group] : gShaderRegexes) {
			eligible.push_back(group.groupIndex);
			if (!group.edits || !group.edits->ChangesBytecode())
				gameEligible.push_back(group.groupIndex);
		}
		DX12ShaderRegexDiskResult record;
		Require(cache->Read(hash, "cs", *key, eligible, gameEligible, record) && !record.bytecode.empty() &&
			!record.gameGroups.empty() && record.groups != record.gameGroups, "record retains distinct edited and game command groups");
		if (structured) {
			const auto other = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
				"RWStructuredBuffer<uint2> output : register(u0); [RootSignature(\"UAV(u0)\")] "
				"[numthreads(1,1,1)] void main(){output[1].x=53;}", (ini.parent_path() / L"wide.hlsl").wstring(),
				"cs_6_0", diagnostics);
			Require(bool(other), diagnostics.c_str());
			const auto wide = tagAndSign(other);
			const std::span<const uint8_t> bytes(static_cast<const uint8_t *>(wide->GetBufferPointer()), wide->GetBufferSize());
			for (const auto kind : {DXC_PART_ROOT_SIGNATURE, DXC_PART_PRIVATE_DATA, DXC_FOURCC('P','S','V','0')})
				Require(partBytes(input.data(), input.size(), kind) == partBytes(bytes.data(), bytes.size(), kind),
					"the signed stride mismatch preserves the game root, private data and PSV");
			cache->Store(hash, "cs", *key, record.groups, record.gameGroups, bytes, DX12ModGetReloadGenerationFast());
			DX12ShaderRegexDiskResult stored;
			Require(cache->Read(hash, "cs", *key, eligible, gameEligible, stored) &&
				std::ranges::equal(stored.bytecode, bytes) && !DX12ValidateCachedDxilReplacement(input, stored.bytecode),
				"a checksum-valid signed patch with a different structured UAV stride fails the interface check");
			const auto wideStamp = stamp();
			valid();
			Require(std::filesystem::last_write_time(path) != wideStamp &&
				cache->Read(hash, "cs", *key, eligible, gameEligible, stored) && stored.groups == record.groups &&
				stored.gameGroups == record.gameGroups && DX12ValidateCachedDxilReplacement(input, stored.bytecode),
				"F10 rebuilds the incompatible patch and both command group sets");
			const auto repairedStamp = stamp();
			valid();
			Require(std::filesystem::last_write_time(path) == repairedStamp, "the repaired structured patch is reused");
			return;
		}
		for (size_t i = 0; i < key->patch.size(); ++i) {
			auto other = *key;
			other.patch[i][0] ^= 1;
			cache->Store(hash, "cs", other, record.groups, record.gameGroups, record.bytecode, DX12ModGetReloadGenerationFast());
			const auto previous = stamp();
			valid();
			Require(std::filesystem::last_write_time(path) != previous, "reject a checksum-valid record for a different source, rules or toolchain");
		}
		const auto alien = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
			"RWByteAddressBuffer output:register(u0); [RootSignature(\"UAV(u0), CBV(b2)\")] "
			"[numthreads(2,1,1)] void main() { output.Store(0,17); }", (ini.parent_path() / L"alien.hlsl").wstring(), "cs_6_0", diagnostics);
		Require(bool(alien), diagnostics.c_str());
		cache->Store(hash, "cs", *key, record.groups, record.gameGroups,
			{static_cast<const uint8_t *>(alien.data), alien.size}, DX12ModGetReloadGenerationFast());
		const auto alienStamp = stamp();
		valid();
		Require(std::filesystem::last_write_time(path) != alienStamp, "even a valid signed SM6 shader with a different interface is rebuilt");
		auto badSignature = record.bytecode;
		badSignature[4] ^= 0x80;
		cache->Store(hash, "cs", *key, record.groups, record.gameGroups, badSignature, DX12ModGetReloadGenerationFast());
		const auto badStamp = stamp();
		valid();
		Require(std::filesystem::last_write_time(path) != badStamp, "re-signing detects a damaged nonzero digest despite a matching record checksum");
		const auto globalStamp = stamp();
		valid(17);
		Require(std::filesystem::last_write_time(path) != globalStamp, "changing only the global initializer invalidates the old patch");
		const auto constantStamp = stamp();
		valid(17, 54);
		Require(std::filesystem::last_write_time(path) != constantStamp, "changing only the constant initializer invalidates the old patch");
		dispatch("different_instruction", "unused", 17, false);
		const auto miss = stamp();
		dispatch("different_instruction", "unused", 17, false);
		Require(std::filesystem::last_write_time(path) == miss, "an eligible replacement that misses reuses its match-only result");
		Require(dispatch(store, lookup, 53, true, firstGroup + table), "the table declaration links on a cold patch");
		const auto tableStamp = stamp();
		Require(!dispatch(store, lookup, 17, false, firstGroup + table + sameGroup + otherTable),
			"conflicting tables restore the game shader without linking the declaration command");
		Require(gShaderRegexes.contains(L"ShaderRegex0Declaration") && gShaderRegexes.contains(L"ShaderRegexAEdit"),
			"both table declarations survive parsing and conflict during assembly");
		Require(std::filesystem::exists(path) && std::filesystem::last_write_time(path) == tableStamp,
			"a failed table assembly leaves the previous signed record intact");
		Require(dispatch(store, lookup, 53, true, firstGroup + table) && std::filesystem::last_write_time(path) == tableStamp,
			"restoring the valid table after F10 reuses its signed patch and links both groups");
		Require(dispatch(store, lookup, 71, true, firstGroup + otherTable) && std::filesystem::last_write_time(path) != tableStamp,
			"changing the table contents invalidates the cached shader");
		dispatch("different_instruction", nullptr, 17, false, sameGroup + maximum);
		Require(doc.LoadFromFile(ini.c_str()), "load the declaration-only cache configuration");
		const auto onlyDeclarations = DX12ShaderRegexCache::FromIni(doc, true, false);
		const auto declarationKey = onlyDeclarations->Key(DX12DxilDisassemblerVersion(), input);
		migoto::ShaderRegexCacheHeader header{};
		std::ifstream declarationFile(path, std::ios::binary);
		Require(declarationKey && declarationFile.read(reinterpret_cast<char *>(&header), sizeof(header)) &&
			header.Matches(declarationKey->version, declarationKey->rules) && !header.patched,
			"a declaration-only miss uses the source and validator keyed cache");
		return;
	}
	if (structured) {
		const auto checkValid = [&](const std::string &extraRules = {}) {
			const bool linked = dispatch(element, "${1}53${2}", 53, true, extraRules);
			Require(extraRules.empty() || linked, "equivalent resource metadata keeps both command groups");
			const auto selected = DX12ModGetReplacementPipelineState(native);
			Require(selected && DX12ValidateCachedDxilReplacement(
				{static_cast<const uint8_t *>(game->GetBufferPointer()), game->GetBufferSize()}, selected->shaders.back()->bytes),
				"a signed edit retains the structured UAV layout");
		};
		checkValid();
		checkValid(metadataGroup + "!\\{null, (!\\d+), null, null\\}\n"
			"[ShaderRegex0Stride.Pattern.Replace]\n!{!990, ${1}, null, null}\\n!990 = !{}\n");
		checkValid(metadataGroup + "!\\{i32 1, i32 4\\}\n"
			"[ShaderRegex0Stride.Pattern.Replace]\n!{i32 1, i32 4, i32 3, i32 0}\n");
		// Change just the metadata stride. Reflection can still report the original uint element size.
		Require(!dispatch(element, "${1}53${2}", 17, false, badStride),
			"F10 rolls back both groups when the driver would write to byte 8 instead of byte 4");
		checkValid();
		return;
	}
	dispatch("not_present", "wrong", 17, false);
	const auto sourceHash = DX12ModHashShaderBytecode(game->GetBufferPointer(), game->GetBufferSize());
	wchar_t exportStem[64];
	swprintf_s(exportStem, L"%016llx-cs", sourceHash);
	const auto exportDir = ini.parent_path() / L"export_only";
	const auto exported = exportDir / (std::wstring(exportStem) + L"_regex.txt");
	const auto readExport = [&] {
		std::ifstream file(exported, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), {});
	};
	const auto exportOnly = "[Rendering]\nexport_fixed=1\ncache_shaders=0\ncache_directory=" + exportDir.string() + "\n";
	dispatch(constant, "invalid LLVM IR", 17, false, exportOnly);
	const auto rejected = readExport();
	Require(rejected.starts_with(";[ShaderRegexAEdit]\n") && rejected.find("invalid LLVM IR") != rejected.npos &&
		!std::filesystem::exists(exportDir / (std::wstring(exportStem) + L"_dx12_regex.dat")),
		"failed DXIL assembly exports its diagnostic candidate even with binary cache writes disabled");
	dispatch(declaredStore.c_str(), useMaximum, 53, true, firstGroup + maximum + exportOnly);
	const auto successful = readExport();
	Require(successful.starts_with(";[ShaderRegex0Declaration][ShaderRegexAEdit]\n") &&
		successful.find("%modValue = call i32 @dx.op.binary.i32") != successful.npos,
		"a later F10 replaces the owned diagnostic with the ordered groups and accepted source");
	dispatch("not_present", "wrong", 17, false, exportOnly);
	Require(!std::filesystem::exists(exported), "a cold DXIL miss cleans its generated candidate");
	std::filesystem::remove(exportDir);
	dispatch(constant, "${1}53${2}", 53, true, {}, {}, true);
	dispatch(constant, "${1}53${2}", 17, false, "[ShaderRegexDError]\nshader_model=cs_6_0\n[ShaderRegexDError.Pattern]\ni32 53\n"
		"[ShaderRegexDError.Pattern.Replace]\n${undefined_capture}\n");
	dispatch("BufferStore\\(uav,", "comment-only(uav,", 17, false);
	dispatch(constant, "invalid LLVM IR", 17, false, {}, {}, true);
	dispatch("i32 undef, i8 1\\)", "i32 undef, i8 0)", 17, false); // valid LLVM, invalid DXIL UAV write mask
	dispatch("i32 1, i32 1, i32 1}", "i32 2, i32 1, i32 1}", 17, false); // changed PSV thread group size
	const std::string constantDecl = "@modAnswer = internal constant i32 53, align 4\n";
	constexpr auto readConstant = R"(%modValue = load i32, i32* @modAnswer, align 4\n${1}%modValue${2})";
	dispatch(store, readConstant, 53, true, sameGroup + constantDecl + constantDecl);
	dispatch(store, readConstant, 17, false, sameGroup + constantDecl + "@modAnswer = internal constant i32 7\n");
	dispatch("^define void @main", nullptr, 17, false, sameGroup + constantDecl);
	dispatch(store, readConstant, 53, true, firstGroup + constantDecl);
	dispatch(store, readConstant, 17, false, sameGroup + "@modAnswer = private constant i32 71\n");
	dispatch(store, lookup, 53, true, sameGroup + table + table);
	dispatch("^define void @main", nullptr, 17, false, sameGroup + table);
	Require(!dispatch(store, lookup, 17, false, firstGroup + table + sameGroup + otherTable),
		"conflicting lookup tables roll back both declaration and replacement commands");
	dispatch(store, lookup, 17, false, sameGroup + "@modTable = internal unnamed_addr constant [2 x i32] [i32 11, i32 53]\n");
	for (const auto *unsupported : {"internal unnamed_addr addrspace(3)", "internal unnamed_addr unnamed_addr",
		"internal local_unnamed_addr", "private unnamed_addr"}) {
		dispatch(constant, "${1}53${2}", 17, false, sameGroup + "@modTable = " + unsupported + " constant i32 53\n");
		Require(!gShaderRegexes.contains(L"ShaderRegexAEdit"), unsupported);
	}
	Require(dispatch(store, lookup, 71, true, firstGroup +
		"@modTable = internal unnamed_addr addrspace(0) constant [3 x i32] [i32 11, i32 71, i32 53], align 4\n"),
		"a later group can read the explicitly addressed constant table after F10");
	dispatch(store, readConstant, 71, true, sameGroup + "@modAnswer = internal constant i32 71, align 4\n");
	dispatch(store, readConstant, 71, true, sameGroup + "@modAnswer = internal addrspace(0) constant i32 71, align 4\n");
	dispatch(store, readConstant, 17, false, sameGroup + constantDecl + "@main = internal constant i32 7\n");
	constexpr auto useLocal =
		R"(%seed = load i32, i32* @modLocal, align 4\n%next = add i32 %seed, 42\n)"
		R"(store i32 %next, i32* @modLocal, align 4\n%modValue = load i32, i32* @modLocal, align 4\n${1}%modValue${2})";
	dispatch(store, useLocal, 53, true, sameGroup + localDecl + localDecl);
	dispatch("^define void @main", nullptr, 17, false, sameGroup + localDecl);
	Require(!dispatch(store, useLocal, 17, false, firstGroup + localDecl + sameGroup +
		"@modLocal = internal global i32 17, align 4\n"),
		"conflicting initializers roll back the variable and the edit using it");
	dispatch(store, useLocal, 17, false, sameGroup + "@modLocal = internal global i32, align 4\n");
	dispatch(store, useLocal, 17, false, sameGroup + "@modLocal = internal global float 1.0, align 4\n");
	dispatch(store, useLocal, 17, false, sameGroup + "@modLocal = external global i32\n");
	// Use a self-contained replacement so a missing symbol cannot mask a parser error.
	for (const auto *unsupported : {
		"internal addrspace(1) global i32 11", "internal addrspace(3) global i32 11",
		"internal addrspace(1) constant i32 11", "internal addrspace(3) constant i32 11",
		"private addrspace(0) global i32 11", "external addrspace(0) constant i32",
		"internal unnamed_addr global i32 11", "internal addrspace(0) unnamed_addr constant i32 11",
		"internal addrspace(0) addrspace(3) global i32 11", "internal addrspace(0) constant"}) {
		dispatch(constant, "${1}53${2}", 17, false, sameGroup + "@modLocal = " + unsupported + "\n");
		Require(!gShaderRegexes.contains(L"ShaderRegexAEdit"), unsupported);
	}
	Require(!dispatch(store, readConstant, 17, false, firstGroup + "@modAnswer = internal addrspace(0) constant i32, align 4\n") &&
		gShaderRegexes.contains(L"ShaderRegex0Declaration"), "an invalid constant initializer rolls back both linked groups at assembly");
	Require(!dispatch(store, useLocal, 17, false, firstGroup + "@modLocal = internal addrspace(0) global i32, align 4\n") &&
		gShaderRegexes.contains(L"ShaderRegex0Declaration"), "an invalid global initializer rolls back both linked groups at assembly");
	Require(dispatch(store, useLocal, 59, true, firstGroup + "@modLocal = internal addrspace(0) global i32 17, align 4\n"),
		"a later group reads and updates the reloaded per-invocation initializer");
	const std::string sharedDecl = "@modScratch = external addrspace(3) global i32, align 4\n";
	constexpr auto useShared =
		R"(store i32 53, i32 addrspace(3)* @modScratch, align 4\n)"
		R"(%modValue = load i32, i32 addrspace(3)* @modScratch, align 4\n${1}%modValue${2})";
	dispatch(store, useShared, 53, true, sameGroup + sharedDecl + sharedDecl);
	dispatch("^define void @main", nullptr, 17, false, sameGroup + sharedDecl);
	Require(!dispatch(store, useShared, 17, false, firstGroup + sharedDecl + sameGroup +
		"@modScratch = external addrspace(3) global [2 x i32], align 4\n"),
		"conflicting groupshared declarations restore the game shader and commands");
	dispatch(store, useShared, 17, false, sameGroup + "@modScratch = external addrspace(3) global i32 7\n");
	dispatch(store, useShared, 17, false, sameGroup + "@modScratch = external addrspace(1) global i32\n");
	Require(dispatch(store, useShared, 53, true, firstGroup + sharedDecl),
		"a later edit can use groupshared memory from a preceding group after reload");
	// Explicitly quoted names, including hex-escaped bytes and literal dollar
	// signs, belong to the author. Allocate the two temps around them.
	constexpr auto useTemps =
		R"(%"_\\2E0.0" = add i32 40, 10\n%"literal$$scratch" = add i32 %"_\\2E0.0", 1\n)"
		R"(${scratch} = add i32 %"literal\\24scratch", 1\n$scratchMore = add i32 $scratch, 1\n)"
		R"(%modValue = add i32 ${scratchMore}, 0\n${1}%modValue${2})";
	dispatch(store, useTemps, 53, true, {}, "scratchMore scratch scratch");
	const std::string firstTempGroup = "[ShaderRegex0First]\nshader_model=cs_6_0\ntemps=scratch\n"
		"$declared=$declared+1\n[ShaderRegex0First.Pattern]\n" + std::string(store) +
		"\n[ShaderRegex0First.Pattern.Replace]\n$scratch = add i32 17, 1\\n${1}17${2}\n";
	constexpr auto nextTemp = R"($scratch = add i32 52, 1\n%modValue = add i32 ${scratch}, 0\n${1}%modValue${2})";
	Require(dispatch(store, nextTemp, 53, true, firstTempGroup, "scratch"),
		"separate matching groups can reuse a temp name without redefining the earlier SSA value");
	dispatch(store, R"($scratch = add i32 1, 2\n$scratch = add i32 3, 4\n${1}$scratch${2})",
		17, false, {}, "scratch"); // SSA permits one definition.
	std::string captureConflict = store;
	captureConflict.replace(captureConflict.find("(["), 1, "(?<scratch>");
	dispatch(captureConflict.c_str(), useTemps, 17, false, {}, "scratch scratchMore");
	dispatch(store, useTemps, 53, true, {}, "scratchMore scratch"); // F10 recovery
	dispatch(store, useMaximum, 17, false); // unresolved reference
	dispatch(store, useMaximum, 53, true, sameGroup + maximum + maximum);
	dispatch(store, typedMaximum, 17, false, sameGroup + maximum + inner); // missing outer definition
	dispatch("^define void @main", nullptr, 17, false, sameGroup + inner + outer); // unused types alone
	dispatch("BufferStore\\(uav,", "comment-only(uav,", 17, false, sameGroup + inner);
	Require(dispatch(declaredStore.c_str(), typedMaximum, 53, true, firstGroup + inner + maximum +
		sameGroup + inner + outer + outer), "named types from both groups size the aggregate used by the dispatch");
	Require(!dispatch(declaredStore.c_str(), typedMaximum, 17, false, firstGroup + inner + maximum +
		sameGroup + "%ModInner = type { float }\n" + outer), "a conflicting type rolls back both edited groups");
	Require(dispatch(declaredStore.c_str(), useMaximum, 53, true, firstGroup + maximum + sameGroup + maximum),
		"earlier declaration group links its command when the later call is accepted");
	Require(!dispatch(store, useMaximum, 17, false, firstGroup + maximum + sameGroup + "declare i32 @dx.op.binary.i32(i32)\n"),
		"conflicting prototypes roll back both the declaration and replacement groups");
	dispatch(store, useMaximum, 17, false, "[ShaderRegex0Declaration]\nshader_model=cs_6_0\n"
		"[ShaderRegex0Declaration.Pattern]\nabsent_instruction\n[ShaderRegex0Declaration.InsertDeclarations]\n" + maximum);
	dispatch("^define void @main", nullptr, 17, false, sameGroup + maximum); // DXIL rejects an unused external function
	const auto gameText = DX12DisassembleDxil({static_cast<const uint8_t *>(game->GetBufferPointer()), game->GetBufferSize()});
	Require(bool(gameText), "obtain the original DXIL declaration");
	const std::string_view listing(gameText->GetStringPointer(), gameText->GetStringLength());
	const auto prototype = listing.find("declare void @dx.op.bufferStore.i32(");
	Require(prototype != listing.npos, "find the exact DXC-rendered declaration including its attributes");
	const auto existing = std::string(listing.substr(prototype, listing.find('\n', prototype) - prototype)) + "\n";
	dispatch("^define void @main", nullptr, 17, false, sameGroup + existing);
	dispatch(store, useMaximum, 53, true, sameGroup + existing + maximum);
	dispatch(store, typedMaximum, 53, true, sameGroup + "%dx.types.Handle = type { i8* }\n" + inner + outer + maximum);
	dispatch(store, typedMaximum, 17, false, sameGroup + "%dx.types.Handle = type { i32 }\n" + inner + outer + maximum);
	dispatch(store, useMaximum, 53, true, firstGroup + maximum); // F10 after failed validation
	dispatch(constant, "${1}53${2}", 53, true);
}

void TestDxilShaderRegex(ID3D12Device *device, DxilCachePass cachePass = DxilCachePass::None)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap DXIL regex device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	if (cachePass != DxilCachePass::None) {
		for (const bool structured : {false, true})
			TestDxilRegexReplacement(device, wrapped.Get(), std::filesystem::current_path() / L"d3dx.ini", cachePass, structured);
		return;
	}
	const auto directory = std::filesystem::current_path() /
		(L"dxil-regex-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	const auto cache = directory / L"cache";
	const auto ini = directory / L"d3dx.ini";
	Require(std::filesystem::create_directories(cache), "create private DXIL cache fixture");

	std::string diagnostics;
	const auto code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
		"[numthreads(2,1,1)] void main() { GroupMemoryBarrierWithGroupSync(); }",
		(directory / L"barrier.hlsl").wstring(), "cs_6_0", diagnostics);
	Require(bool(code), diagnostics.c_str());
	const auto listing = [&] {
		const auto text = DX12DisassembleDxil({static_cast<const uint8_t *>(code.data), code.size});
		return text ? std::string(text->GetStringPointer(), text->GetStringLength()) : std::string{};
	};
	std::string otherThread;
	std::thread worker([&] { otherThread = listing(); });
	const auto callerThread = listing();
	worker.join();
	Require(callerThread == otherThread && callerThread.find("call void @dx.op.barrier") != std::string::npos,
		"F9 and recording threads obtain identical UTF-8 DXIL instructions");

	D3D12_ROOT_SIGNATURE_DESC signature{};
	ComPtr<ID3DBlob> serialized;
	Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {code.data, code.size};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	auto *native = DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get());
	DX12PsoShaderInfo info;
	Require(DX12GetPipelineStateShaderInfo(native, &info) && info.csModel == "cs_6_0" &&
		info.cs == DX12ModHashShaderBytecode(code.data, code.size), "wrapped game PSO retains original DXIL identity");

	const char *barrier = R"(^\s*call void @dx\.op\.barrier\()";
	const auto writeRules = [&](const char *pattern) {
		std::ofstream file(ini);
		file << "[Rendering]\ncache_directory=" << cache.string() << "\ncache_shaders=1\n"
			"[Constants]\nglobal $hit=0\nglobal $after=0\nglobal $unexpected=0\n"
			"[ShaderRegexBarrier]\nshader_model=cs_6_0\n$hit=$hit+1\npost $after=$after+1\n"
			"[ShaderRegexBarrier.Pattern]\n" << pattern << "\n"
			"[ShaderRegexWrongStage]\nshader_model=ps_6_0 cs_6_1\n$unexpected=1\n[ShaderRegexWrongStage.Pattern]\n.*\n"
			"[ShaderRegexExcluded]\nshader_model=cs_6_0\nexclude_hash=" << std::hex << info.cs <<
			"\n$unexpected=2\n[ShaderRegexExcluded.Pattern]\n.*\n"
			"[ShaderRegexEdit]\nshader_model=cs_5_0 cs_6_0\ntemps=tmp\n$unexpected=3\n[ShaderRegexEdit.Pattern]\n.*\n"
			"[ShaderRegexEdit.Pattern.Replace]\nret\n[ShaderRegexEdit.InsertDeclarations]\ndcl_temps 1\n"
			"[ShaderRegexDecl]\nshader_model=cs_6_0\n$unexpected=4\n[ShaderRegexDecl.Pattern]\n.*\n"
			"[ShaderRegexDecl.InsertDeclarations]\ndcl_temps 1\n"
			"[ShaderRegexDxilModelOnly]\nshader_model=ps_5_0 ps_6_0\n[ShaderRegexDxilModelOnly.InsertDeclarations]\n"
			"declare i32 @dx.op.binary.i32(i32, i32, i32) nounwind readnone\n%ModModelOnly = type { i32 }\n";
	};
	writeRules(barrier);
	bool warnings = false;
	Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, &warnings) && warnings, "unsupported DXIL edits are diagnosed");
	DX12ModRefreshRuntimeStateAfterReload();
	Require(gShaderRegexes.at(L"ShaderRegexEdit").shaderModels == std::vector<std::string>{"cs_5_0"} &&
		!gShaderRegexes.contains(L"ShaderRegexDecl"), "mixed-profile edit keeps its DXBC rule only");
	const auto &modelOnly = gShaderRegexes.at(L"ShaderRegexDxilModelOnly");
	Require(modelOnly.shaderModels == std::vector<std::string>{"ps_6_0"} && !modelOnly.edits,
		"DXIL types and function prototypes keep the SM6 model, and a model-only group does not edit bytecode");

	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
	recording.list->SetComputeRootSignature(root.Get());
	const auto dispatch = [&](bool expectHit) {
		MigotoCommandVmUtils::State vm;
		const auto before = vm.Evaluate(L"$hit"), after = vm.Evaluate(L"$after");
		recording.list->SetPipelineState(pipeline.Get());
		recording.list->Dispatch(1, 1, 1);
		Require(vm.Evaluate(L"$hit") == before + expectHit && vm.Evaluate(L"$after") == after + expectHit &&
			vm.Evaluate(L"$unexpected") == 0, "only matching DXIL commands run across an ordinary dispatch");
		Require(!DX12ModGetReplacementPipelineState(native), "DXIL regex creates no replacement pipeline");
	};
	wchar_t name[80];
	swprintf_s(name, L"%016llx-cs_dx12_regex.dat", info.cs);
	const auto record = cache / name;
	const auto checkCache = [&](unsigned matches) {
		migoto::ShaderRegexCacheHeader header{};
		std::ifstream file(record, std::ios::binary);
		Require(bool(file.read(reinterpret_cast<char *>(&header), sizeof(header))) && !header.patched &&
			header.num_matches == matches && std::filesystem::file_size(record) == header.MetadataSize() + sizeof(uint32_t),
			"DXIL disk record contains match IDs and zero bytecode");
	};
	dispatch(true);
	checkCache(1);
	const auto stamp = std::filesystem::last_write_time(record) - std::chrono::hours(1);
	std::filesystem::last_write_time(record, stamp);
	const auto stored = std::filesystem::last_write_time(record);
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	dispatch(true);
	Require(std::filesystem::last_write_time(record) == stored, "unchanged rules reuse the disk match after F10");
	writeRules("instruction_that_is_absent");
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	dispatch(false);
	checkCache(0);
	writeRules(barrier);
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	dispatch(true);
	checkCache(1);
	Check(recording.list->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	ID3D12CommandList *batch[]{DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get())};
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	// A group shared by two matching graphics stages runs once per game draw.
	std::ofstream(ini) << "[Constants]\nglobal $draw_hits=0\n[ShaderRegexGraphics]\nshader_model=vs_6_0 ps_6_0\n"
		"$draw_hits=$draw_hits+1\nhandling=skip\n[ShaderRegexGraphics.Pattern]\n"
		R"(^\s*call void @dx\.op\.storeOutput\.f32\()" "\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	const auto vertex = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
		"float4 main() : SV_Position { return float4(0,0,0,1); }", (directory / L"draw.hlsl").wstring(), "vs_6_0", diagnostics);
	const auto pixel = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
		"float4 main() : SV_Target { return float4(1,0,0,1); }", (directory / L"draw.hlsl").wstring(), "ps_6_0", diagnostics);
	Require(vertex && pixel, "compile real graphics DXIL");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &graphics);
	graphics.VS = {vertex.data, vertex.size};
	graphics.PS = {pixel.data, pixel.size};
	graphics.pRootSignature = root.Get();
	ComPtr<ID3D12PipelineState> graphicsPipeline;
	Check(wrapped->CreateGraphicsPipelineState(&graphics, IID_PPV_ARGS(&graphicsPipeline)));
	List draw(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	draw.list->SetGraphicsRootSignature(root.Get());
	draw.list->SetPipelineState(graphicsPipeline.Get());
	draw.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	draw.list->DrawInstanced(3, 1, 0, 0);
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$draw_hits") == 1,
		"matching SM6 VS and PS link one command group on the real draw path");
	Check(draw.list->Close());
	std::ofstream(ini) << "[Constants]\nglobal $draw_edits=0\nglobal $post_edits=0\n"
		"[ShaderRegexGraphics]\nshader_model=vs_6_0 ps_6_0\nfilter_index=-3.5\n"
		"post $post_edits=$post_edits+$draw_edits*(vs == -3.5 && ps == -3.5)\n"
		"$draw_edits=$draw_edits+1\nhandling=skip\n"
		"[ShaderRegexGraphics.Pattern]\nfloat 1\\.000000e\\+00\\)\n"
		"[ShaderRegexGraphics.Pattern.Replace]\nfloat 5.000000e-01)\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, ini.c_str());
	const auto selected = DX12ModGetReplacementPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(graphicsPipeline.Get()));
	Require(selected && selected->pipeline && selected->shaders[0] && selected->shaders[0]->FromRegex() &&
		selected->shaders[4] && selected->shaders[4]->FromRegex(), "driver creates graphics PSO with edited VS and PS DXIL");
	List editedDraw(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	editedDraw.list->SetGraphicsRootSignature(root.Get());
	editedDraw.list->SetPipelineState(graphicsPipeline.Get());
	editedDraw.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	editedDraw.list->DrawInstanced(3, 1, 0, 0);
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$draw_edits") == 1,
		"VS and PS with accepted DXIL replacements link one command group");
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$post_edits") == 1,
		"the shared graphics post assignment runs once after pre, reading both bound DXIL patch indices");
	Check(editedDraw.list->Close());
	TestDxilRegexReplacement(device, wrapped.Get(), ini);
	TestDxilRegexReplacement(device, wrapped.Get(), ini, DxilCachePass::None, true);
	std::filesystem::remove(record);
	std::filesystem::remove(cache);
	std::filesystem::remove(ini);
	std::filesystem::remove(directory);
}

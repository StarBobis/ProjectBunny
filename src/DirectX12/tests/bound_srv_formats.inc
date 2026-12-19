struct NativePaletteSlotSpec {
	DXGI_FORMAT format;
	UINT width;
	UINT height;
	UINT16 mips;
};

void TestBoundSrvProperties(ID3D12Device *device)
{
	const auto ini = std::filesystem::current_path() / (L"bound-srv-formats-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	constexpr UINT stages = DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY | DX12_MOD_HOT_COMPUTE_SRV_PROPERTY;
	constexpr UINT properties = stages | DX12_MOD_HOT_IA_PROPERTY;
	const auto reload = [&](std::string_view condition, UINT expected, std::string_view rules = {}) {
		std::ofstream(ini) << "[ShaderOverrideBoundFormats]\nhash=0123456789abcdef\nrun=commandlistFORMAT\n"
			"[CommandListFormat]\nif " << condition << "\nhandling=skip\nendif\n"
			"[CommandListUnused]\nif cs-t0->format || ps-t0->format\nhandling=skip\nendif\n"
			"[ResourceLargeRoot]\ntype=Buffer\nstride=4\narray=128\n"
			"[ResourceTailRoot]\ntype=Buffer\nstride=4\narray=56\n"
			"[ResourceShortRoot]\ntype=Buffer\nstride=4\narray=55\n"
			"[ResourceUnalignedRoot]\ntype=Buffer\nstride=1\narray=225\n" << rules;
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load bound SRV format conditions");
		DX12ModRefreshRuntimeStateAfterReload();
		const auto actual = DX12ModGetHotPathFlags() & properties;
		if (actual != expected)
			fprintf(stderr, "getter condition %.*s activated flags %x, expected %x\n", static_cast<int>(condition.size()), condition.data(), actual, expected);
		Require(actual == expected, "only reachable, valid slot expressions request stage tracking");
	};
	reload("ps-t128->format", 0);
	reload("ps-t128", 0);
	reload("vs-t128->tocandidate", 0);
	reload("gs-t127->tocandidate", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("ds-t127", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("xs-t3->format", 0);
	reload("gs-t128->format", 0);
	reload("ds-t3->width", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("cs-t3->mips", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("ds-t3->unknown", 0);
	reload("ds-t3->stride", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("cs-u0->format", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("CS-U63->size", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("ps-u0->size", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("PS-U63->format", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	for (const auto *getter : {"cs-u64->format", "ps-u64->size", "vs-u0->width"})
		reload(getter, 0);
	for (const auto *getter : {"cs-u0->offset", "cs-u1->tocandidate", "cs-u0", "cs-cb1->format"})
		reload(getter, DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("cs-u0->originalformat || ps-u63->getmatchformat", 0);
	reload("cs-cb13->stride", 0);
	reload("hs-cb14->size", 0);
	reload("xs-cb1->offset", 0);
	reload("vs-t0->offset", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("ResourceTailRoot->offset", 0);
	reload("hs-cb13->offset || CS-CB0->SIZE", stages);
	for (const auto *getter : {"vs-t3->format", "HS-T3->format", "ds-t3->format", "gs-t3->format"})
		reload(getter, DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("ps-t3->format", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	reload("cs-t127->format", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("cs-t127", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("CS-T0->TOCANDIDATE", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	reload("cs-t128", 0);
	reload("cs-t128->tocandidate", 0);
	const auto hashTracking = [] {
		return DX12HotPathState::NeedsTextureHashTracking(DX12HotPathState::HookWorkFlags);
	};
	constexpr auto hashRule = "[Constants]\nglobal $unused=0\n[TextureOverrideExact]\nhash=abcd1234\nfilter_index=2\n"
		"[CommandListUnreachable]\n$unused=ps-t3\n";
	reload("ps-t3->tocandidate", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY, hashRule);
	Require(hashTracking(), "candidate-only expressions can need native content hashes");
	reload("cs-t3->format", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, hashRule);
	Require(!hashTracking(), "ordinary getters and unreachable filters do not track texture copies");
	const auto computeRegex = std::string(hashRule) +
		"[ShaderRegexComputeFilter]\nshader_model=cs_5_0\nrun=CommandListSharedFilter\n"
		"[CommandListSharedFilter]\nif cs-t3->width || ps-t3->tocandidate\nhandling=skip\nendif\n";
	reload("1", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, computeRegex);
	Require(!hashTracking(), "a CS-only regex cannot observe a graphics filter in a shared list");
	reload("1", stages, computeRegex + "[ShaderRegexPixelFilter]\nshader_model=ps_5_0\nrun=CommandListSharedFilter\n");
	Require(hashTracking(), "a graphics caller still needs the filter in the shared list");
	reload("cs-t3", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, "[TextureOverrideFuzzy]\nmatch_width=1\n");
	Require(!hashTracking(), "dimension-only filters do not track texture copies");
	const auto observingGraphics = [] {
		return (DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed) & 1) != 0;
	};
	const std::string storeOnly = "[Constants]\nglobal $probe=0\n[ShaderOverrideStoreOnly]\nhash=123456789abcdef0\n"
		"run=CommandListNested\n[CommandListNested]\nstore=$probe,vs-cb0,0\n";
	reload("1", 0, storeOnly + "[CommandListUnusedWrite]\nps-t3=null\n");
	Require((DX12ModGetHotPathFlags() & DX12_MOD_HOT_STORE_CBV) && !observingGraphics(),
		"a CBV store and an unreachable slot write do not observe graphics SRV tables");
	reload("1", 0, storeOnly + "ps-t3=null\n");
	Require(observingGraphics() && !hashTracking(),
		"a reachable nested slot write uses the resident table without enabling getters or hashes");
	const auto tableRequested = [] {
		return (DX12ModGetHotPathFlags() & DX12_MOD_HOT_GRAPHICS_SRV_TABLE) != 0;
	};
	const auto computeWrite = storeOnly +
		"[ShaderRegexComputeWrite]\nshader_model=cs_5_0\nps-t0=null\nrun=CommandListSharedWrite\n"
		"[CommandListSharedWrite]\nvs-t0=null\n";
	reload("1", 0, computeWrite);
	Require(!tableRequested() && !observingGraphics() && !hashTracking(),
		"a CS-only regex cannot write graphics slots in its root or child");
	reload("1", 0, computeWrite + "[ShaderRegexPixelWrite]\nshader_model=ps_5_0\nrun=CommandListSharedWrite\n");
	Require(tableRequested() && observingGraphics(), "a graphics caller still requests the shared table");
	reload("1", 0, computeWrite + "[Present]\nrun=CommandListSharedWrite\n");
	Require(tableRequested() && observingGraphics(), "the game Present path still observes the shared table");
	reload("1", 0, computeWrite + "ResourceCaptured=ref ps-t0\n[ResourceCaptured]\n");
	Require(tableRequested() && observingGraphics(), "a Dispatch ref still requests the source graphics table");
	reload("ps-t3->format || cs-t3->format", stages);

	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap bound SRV test device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0};
	D3D12_ROOT_PARAMETER parameters[5]{};
	for (auto &p : parameters) {
		p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		p.DescriptorTable = {1, &range};
	}
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_HULL;
	parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
	parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
	const auto root = [&](UINT count, D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE) {
		const D3D12_ROOT_SIGNATURE_DESC desc{count, parameters, 0, nullptr, flags};
		ComPtr<ID3DBlob> encoded;
		ComPtr<ID3D12RootSignature> signature;
		Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr));
		Check(wrapped->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(), IID_PPV_ARGS(&signature)));
		return signature;
	};
	const auto graphics = root(5);
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	const auto denyHull = root(1, D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);
	const auto denyPixel = root(1, D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
	parameters[1] = {};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	parameters[1].Descriptor.ShaderRegister = 127;
	const auto compute = root(2);
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap, alternate;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto stride = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto first = heap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE second{first.ptr + stride};
	const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
	const D3D12_GPU_DESCRIPTOR_HANDLE next{gpu.ptr + stride};

	D3D12_HEAP_PROPERTIES props{};
	props.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = 16;
	image.Height = 8;
	image.DepthOrArraySize = 2;
	image.MipLevels = 3;
	image.SampleDesc.Count = 1;
	image.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
	ComPtr<ID3D12Resource> texture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)));
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R8G8B8A8_UINT;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2DArray.MostDetailedMip = 1;
	view.Texture2DArray.MipLevels = 1;
	view.Texture2DArray.FirstArraySlice = 1;
	view.Texture2DArray.ArraySize = 1;
	wrapped->CreateShaderResourceView(texture.Get(), &view, first);
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	wrapped->CreateShaderResourceView(texture.Get(), &view, second);

	List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = commands.list.Get();
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor executor(device, native, {}, {}, &replacement);
	const auto check = [&](const wchar_t *expression, float expected) {
		const auto value = executor.mVm.Evaluate(expression, {});
		if (value != expected)
			fprintf(stderr, "bound getter %ls returned %g, expected %g\n", expression, value, expected);
		Require(value == expected, "bound SRV expression uses the current view, stage and register");
	};
	list->SetDescriptorHeaps(1, heap.GetAddressOf());
	list->SetGraphicsRootSignature(graphics.Get());
	list->SetGraphicsRootDescriptorTable(0, next);
	list->SetComputeRootSignature(compute.Get());
	list->SetComputeRootDescriptorTable(0, next);
	check(L"ps-t3->format", -2);
	list->SetGraphicsRootDescriptorTable(1, gpu);
	list->SetGraphicsRootDescriptorTable(2, gpu);
	list->SetGraphicsRootDescriptorTable(3, next);
	check(L"PS-T3->FORMAT", DXGI_FORMAT_R8G8B8A8_UINT);
	check(L"Vs-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
	check(L"HS-T3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	check(L"ds-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
	check(L"vs-t3->width", 16);
	check(L"hs-t3->height", 8);
	check(L"ds-t3->array", 2);
	check(L"cs-t3->mips", 3);
	check(L"gs-t3->width", -2);
	check(L"gs-t3->format", -2);
	list->SetGraphicsRootDescriptorTable(4, gpu);
	check(L"gs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	list->SetGraphicsRootSignature(denyHull.Get());
	list->SetGraphicsRootDescriptorTable(0, gpu);
	check(L"gs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	check(L"hs-t3->format", -2);
	list->SetGraphicsRootSignature(graphics.Get());
	list->SetGraphicsRootDescriptorTable(0, next);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
	list->SetGraphicsRootDescriptorTable(1, next);
	check(L"ps-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	wrapped->CreateShaderResourceView(texture.Get(), &view, second);
	check(L"ps-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM);
	// Descriptor copy sources must come from a CPU-only heap.
	auto stagingDesc = heapDesc;
	stagingDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	ComPtr<ID3D12DescriptorHeap> staging;
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	const auto source = staging->GetCPUDescriptorHandleForHeapStart();
	view.Format = DXGI_FORMAT_R8G8B8A8_UINT;
	wrapped->CreateShaderResourceView(texture.Get(), &view, source);
	wrapped->CopyDescriptorsSimple(1, second, source, heapDesc.Type);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	wrapped->CreateShaderResourceView(nullptr, &view, second);
	check(L"cs-t3->format", -2);
	check(L"ps-t3->format", -2);
	check(L"cs-t3->array", -2);
	check(L"ps-t3->size", -2);
	check(L"ps-t3->stride", -2);
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	image.DepthOrArraySize = 4;
	image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	ComPtr<ID3D12Resource> typedTexture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&typedTexture)));
	wrapped->CreateShaderResourceView(typedTexture.Get(), nullptr, second);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM);
	check(L"cs-t3->width", 16);
	check(L"ps-t3->height", 8);
	check(L"cs-t3->mips", 3);
	check(L"ps-t3->array", -4);
	check(L"ps-t3->size", -3);
	check(L"ps-t3->stride", -3);
	typedTexture.Reset();
	check(L"cs-t3->mips", -2);
	check(L"cs-t3->format", -2);
	const auto buffer = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT);
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = 4;
	view.Format = DXGI_FORMAT_R32_FLOAT;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"cs-t3->format", DXGI_FORMAT_R32_FLOAT);
	check(L"ps-t3->width", -4);
	check(L"ps-t3->size", 256);
	check(L"cs-t3->size", 256);
	check(L"ps-t3->stride", -1);
	check(L"cs-t3->mips", -4);
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"cs-t3->format", DXGI_FORMAT_R32_TYPELESS);
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
	view.Format = DXGI_FORMAT_UNKNOWN;
	view.Buffer.StructureByteStride = 4;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"ps-t3->format", -1);
	check(L"ps-t3->stride", 4);
	check(L"cs-t127->format", -2);
	list->SetComputeRootShaderResourceView(1, buffer->GetGPUVirtualAddress() + 32);
	check(L"cs-t127->format", -1);
	check(L"cs-t127->height", -4);
	check(L"cs-t127->size", 256);
	const auto assignedRootSize = [&](const wchar_t *name) {
		const auto input = DX12ComputeResourceRef::Capture(name);
		return DX12AssignedComputeSrvProperty(device, native, nullptr, input, migoto::ResourceProperty::ByteSize, 127);
	};
	Require(assignedRootSize(L"ResourceLargeRoot") == 512 && assignedRootSize(L"ResourceTailRoot") == 224,
		"a compatible root replacement reports its own byte size, including an exact fit for the original tail");
	Require(assignedRootSize(L"ResourceShortRoot") == 256 && assignedRootSize(L"ResourceUnalignedRoot") == 256,
		"short or unaligned root replacements leave the original size visible");
	check(L"cs-t127->stride", -1);
	check(L"vs-cb0->stride", 16);
	check(L"CS-CB13->stride", 16);
	const auto samples = GetExpressionRandomSampleCount();
	check(L"ps-t128->format + random(1)", 0);
	check(L"ps-cb14->stride + random(1)", 0);
	check(L"cs-u64->size + random(1)", 0);
	check(L"cs-u0->getmatchformat", -1);
	check(L"ps-u63->originalformat", -1);
	Require(GetExpressionRandomSampleCount() == samples, "invalid register rejected before sampling");
	MigotoCommandVmUtils::ExpressionContext setting;
	setting.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::Setting;
	Require(!MigotoCommandVmUtils::ExpressionParser::ValidSyntax(L"cs-t1->format", setting), "a static setting has no bound descriptor");
	for (const auto mode : {MigotoCommandVmUtils::IniEvaluation::Setting, MigotoCommandVmUtils::IniEvaluation::IndirectDispatch,
		MigotoCommandVmUtils::IniEvaluation::IndirectDraw}) {
		setting.iniEvaluation = mode;
		Require(!MigotoCommandVmUtils::ExpressionParser::ValidSyntax(L"cs-u0->size", setting), "UAV reads require a direct command context");
	}
	// F10 may run while this same game list is open. Its diagnostic state predates
	// the binding to the first view made while neither getter was tracking.
	reload("1", 0);
	list->SetComputeRootDescriptorTable(0, gpu);
	reload("cs-t3->format", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	check(L"cs-t3->format", -2);
	list->SetDescriptorHeaps(1, heap.GetAddressOf());
	list->SetComputeRootSignature(compute.Get());
	list->SetComputeRootDescriptorTable(0, gpu);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	reload("cs-t3->format == DXGI_FORMAT_R8G8B8A8_UINT", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	const auto filter = [&](const wchar_t *expression, float expected) {
		DrawCallParameters call{DrawCall::DrawInstanced, 3};
		DX12CommandListExecutor draw(device, native, {}, call, &replacement);
		const auto value = draw.mVm.Evaluate(expression);
		Require(value == expected && std::signbit(value) == std::signbit(expected),
			"filter reads only live graphics SRVs observed in this tracking epoch");
	};
	list->SetGraphicsRootSignature(graphics.Get());
	list->SetGraphicsRootDescriptorTable(0, gpu);
	reload("vs-t3", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY, "[TextureOverrideBound]\nmatch_width=16\nfilter_index=7\n");
	filter(L"vs-t3", -0.0f);
	{
		DX12CommandListExecutor draw(device, native, {}, {DrawCall::DrawInstanced, 3}, &replacement);
		Require(!draw.mVm.Evaluate(L"0 && ps-t3") && !draw.observedDynamicCommandState,
			"short circuit skips a fixed SRV filter read");
		Require(!draw.mVm.Evaluate(L"0 && ps-t3->tocandidate") && draw.observedDynamicCommandState,
			"candidate queries retain DX11 eager evaluation");
	}
	list->SetDescriptorHeaps(1, heap.GetAddressOf());
	list->SetGraphicsRootSignature(graphics.Get());
	for (UINT i = 0; i < 5; ++i)
		list->SetGraphicsRootDescriptorTable(i, gpu);
	for (const auto *name : {L"vs-t3", L"ps-t3", L"hs-t3", L"ds-t3", L"gs-t3"})
		filter(name, 7);
	list->SetGraphicsRootSignature(denyHull.Get());
	list->SetGraphicsRootDescriptorTable(0, gpu);
	filter(L"hs-t3", -0.0f);
	filter(L"hs-t3->tocandidate", 0);
	filter(L"gs-t3->tocandidate", 1);
	reload("ps-t3->tocandidate", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);
	filter(L"ps-t3", +0.0f);
	filter(L"ps-t3->tocandidate", 0);
	// Run the ordinary Dispatch wrapper with the same t3 table and t127 root.
	// The shader does not consume either descriptor, so rewrites require no queue fence.
	constexpr char sourceCs[] = "[numthreads(1,1,1)] void main() {}";
	ComPtr<ID3DBlob> code;
	Check(D3DCompile(sourceCs, sizeof(sourceCs) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
	cs.pRootSignature = compute.Get();
	cs.CS = {code->GetBufferPointer(), code->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&cs, IID_PPV_ARGS(&pipeline)));
	const auto file = ini.parent_path() / (ini.stem().wstring() + L".dds");
	WriteSinglePixelDds(file, 0xff00ff00);
	{
		reload("ps-t3", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY,
			"[ResourceImage]\nfilename=" + file.filename().string() +
			"\n[TextureOverrideImage]\nmatch_width=1\nfilter_index=11\n"
			"[TextureOverrideBuffer]\nmatch_usage=default\nmatch_byte_width=512\nfilter_index=52\n");
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetGraphicsRootSignature(denyPixel.Get());
		list->SetGraphicsRootDescriptorTable(0, gpu);
		const Bunny::CommandListTarget ps{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
		const Bunny::CommandListTarget vs{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Vertex, 3};
		const auto generation = DX12ModGetReloadGenerationFast();
		std::shared_ptr<DX12DirectDrawPatchList> direct;
		Require(!DX12QueueDirectDrawTexture(device, native, ps, L"ResourceImage", generation, direct) &&
			direct && direct->empty(), "direct SRV write rejects a denied stage on an ALL table");
		Require(DX12QueueDirectDrawTexture(device, native, vs, L"ResourceImage", generation, direct) &&
			!DX12QueueDirectDrawTexture(device, native, ps, L"null", generation, direct) &&
			direct->size() == 1 && direct->front().layoutOnlyStage == D3D12_SHADER_VISIBILITY_VERTEX,
			"denied direct null leaves the allowed stage intact");

		DX12CommandListExecutor draw(device, native, {}, {DrawCall::DrawInstanced, 3}, &replacement);
		std::shared_ptr<const DX12TextureView> saved;
		Require(!draw.ReadGraphicsTexture(ps, saved), "a denied game view cannot be captured by reference");
		Require(draw.ApplySetDescriptorResourceAction(ps, L"ResourceImage") &&
			(!draw.mOrderedGraphicsSrvPatches || draw.mOrderedGraphicsSrvPatches->empty()) &&
			draw.ReadGraphicsTexture(ps, saved) && saved && saved->resource &&
			draw.mVm.Evaluate(L"ps-t3->width == 1 && ps-t3 === -0.0 && ps-t3->tocandidate == 0"),
			"the custom shader retains its logical texture without exposing it to game filters or patching the ALL table");
		Require(draw.ApplySetDescriptorResourceAction(vs, L"ResourceImage") &&
			draw.ApplySetDescriptorResourceAction(ps, L"null") &&
			draw.mOrderedGraphicsSrvPatches && draw.mOrderedGraphicsSrvPatches->size() == 1 &&
			draw.mOrderedGraphicsSrvPatches->front().textureView->resource &&
			draw.mVm.Evaluate(L"vs-t3 == 11 && vs-t3->tocandidate && ps-t3 === -0.0 && ps-t3->width == -2"),
			"ordinary null for a denied stage cannot remove the allowed stage's game patch");
		list->SetGraphicsRootSignature(graphics.Get());
		list->SetGraphicsRootDescriptorTable(1, gpu);
		DX12ModIaReplacement ordered;
		DX12CommandListExecutor rewrite(device, native, {}, {DrawCall::DrawInstanced, 3}, &ordered);
		Require(rewrite.ApplySetDescriptorResourceAction(ps, L"ResourceImage") &&
			!rewrite.ApplySetDescriptorResourceAction(ps, L"ResourceAbsent", true) &&
			rewrite.ReadGraphicsTexture(ps, saved) && saved && saved->resource &&
			rewrite.mVm.Evaluate(L"ps-t3 == 11 && ps-t3->width == 1"),
			"unless_null preserves the queued texture on a failed assignment");
		DX12ModIaReplacement::DrawCall firstDraw{};
		firstDraw.count = 3;
		rewrite.AppendOrderedDraw(firstDraw);
		Require(rewrite.ApplySetDescriptorResourceAction(ps, L"ResourceLargeRoot") &&
			rewrite.mOrderedGraphicsSrvPatches && rewrite.mOrderedGraphicsSrvPatches->empty() &&
			!rewrite.ReadGraphicsTexture(ps, saved) && !saved &&
			rewrite.mVm.Evaluate(L"ps-t3 == 52 && ps-t3->tocandidate && ps-t3->size == 512 && ps-t3->stride == 4"),
			"replacing a DDS with a buffer clears the current patch, ref and texture properties");
		const auto &snapshot = ordered.draws.front().orderedSrvPatches;
		Require(snapshot && snapshot->size() == 1 && snapshot->front().textureView->resource,
			"the preceding draw retains its original DDS snapshot");
		list->SetGraphicsRootSignature(denyHull.Get());
		list->SetGraphicsRootDescriptorTable(0, gpu);
		DX12CommandListExecutor both(device, native, {}, {DrawCall::DrawInstanced, 3}, &replacement);
		Require(both.ApplySetDescriptorResourceAction(vs, L"ResourceImage") &&
			both.mVm.Evaluate(L"ps-t3->width == 16 && ps-t3 === 0.0 && ps-t3->tocandidate == 0"),
			"writing VS on an ALL table leaves the unassigned PS reading its native SRV");
		Require(both.ApplySetDescriptorResourceAction(ps, L"null") &&
			both.ReadGraphicsTexture(vs, saved) && saved && saved->resource &&
			both.mVm.Evaluate(L"vs-t3->width == 1 && vs-t3 == 11 && vs-t3->tocandidate"),
			"PS null leaves the logical VS texture available for ref, property and filter");
		Require(both.ApplySetDescriptorResourceAction(vs, L"ResourceImage") &&
			both.ReadGraphicsTexture(ps, saved) && !saved &&
			both.mVm.Evaluate(L"ps-t3->width == -2 && ps-t3 === -0.0 && ps-t3->tocandidate == 0"),
			"a later VS write does not revive an explicitly cleared PS binding");
		Require(both.ApplySetDescriptorResourceAction(ps, L"ResourceLargeRoot") &&
			both.mOrderedGraphicsSrvPatches && both.mOrderedGraphicsSrvPatches->size() == 1 &&
			both.mOrderedGraphicsSrvPatches->front().textureView->resource &&
			both.mVm.Evaluate(L"ps-t3->size == 512 && vs-t3->width == 1"),
			"a PS buffer does not discard the VS texture on a shared table");
		Require(both.ApplySetDescriptorResourceAction(vs, L"ResourceLargeRoot") &&
			both.mOrderedGraphicsSrvPatches->empty(), "the VS buffer retires its own shared-table patch");
		// Both stages can write the same DDS. Only the last writer owns the
		// physical patch, even when the texture and descriptor are identical.
		Require(both.ApplySetDescriptorResourceAction(vs, L"ResourceImage") &&
			both.ApplySetDescriptorResourceAction(ps, L"ResourceImage") &&
			both.ApplySetDescriptorResourceAction(vs, L"ResourceLargeRoot") &&
			both.mOrderedGraphicsSrvPatches->size() == 1 &&
			both.ReadGraphicsTexture(ps, saved) && saved && saved->resource &&
			both.mOrderedGraphicsSrvPatches->front().textureView == saved &&
			both.mVm.Evaluate(L"vs-t3->size == 512 && vs-t3 == 52 && ps-t3->width == 1 && ps-t3 == 11"),
			"a VS buffer preserves the later PS write to the same ALL slot");
		Require(both.ApplySetDescriptorResourceAction(ps, L"ResourceLargeRoot") &&
			both.mOrderedGraphicsSrvPatches->empty() && !both.ReadGraphicsTexture(ps, saved) && !saved,
			"the PS buffer retires its own shared-table patch and texture reference");
		auto virtualSlot = ps;
		virtualSlot.slot = 100;
		Require(draw.ApplySetDescriptorResourceAction(virtualSlot, L"ResourceImage") &&
			draw.ReadGraphicsTexture(virtualSlot, saved) && saved && saved->resource &&
			draw.mVm.Evaluate(L"ps-t100 == 11 && ps-t100->tocandidate && ps-t100->width == 1"),
			"an undeclared virtual slot still supports ref, filter and property reads on an allowed stage");
	}
	{
		// Hide a switch away from the ALL table while the graphics hooks are idle.
		// Rebinding its old signature must not resurrect the previous table.
		reload("1", 0);
		list->SetGraphicsRootSignature(denyPixel.Get());
		list->SetGraphicsRootDescriptorTable(0, next);
		reload("ps-t3", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY,
			"[ResourceImage]\nfilename=" + file.filename().string() +
			"\n[TextureOverrideGame]\nmatch_width=16\nfilter_index=16\n");
		const auto verify = [&](bool rebound) {
			filter(L"ps-t3", rebound ? 16.0f : -0.0f);
			DX12CommandListExecutor draw(device, native, {}, {DrawCall::DrawInstanced, 3}, &replacement);
			const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
			std::shared_ptr<const DX12TextureView> saved;
			Require(rebound || !draw.ReadGraphicsTexture(target, saved), "F10 cannot revive a stale table for ref");
			Require(draw.ApplySetDescriptorResourceAction(target, L"ResourceImage") &&
				draw.ReadGraphicsTexture(target, saved) && saved && saved->resource,
				"a logical texture remains available while physical bindings are incomplete");
			const bool patched = draw.mOrderedGraphicsSrvPatches && !draw.mOrderedGraphicsSrvPatches->empty();
			Require(patched == rebound, "F10 requires a fresh game table before a physical SRV write");
		};
		verify(false);
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetGraphicsRootSignature(denyHull.Get());
		verify(false);
		list->SetGraphicsRootDescriptorTable(0, gpu);
		verify(true);
	}
	{
		// The VS table changes while tracking is paused. Rebinding only the PS
		// target is enough to queue its write, but cannot safely switch heaps.
		list->SetGraphicsRootSignature(graphics.Get());
		list->SetGraphicsRootDescriptorTable(0, next);
		list->SetGraphicsRootDescriptorTable(1, gpu);
		reload("1", 0);
		list->SetGraphicsRootDescriptorTable(0, gpu);
		reload("ps-t3", DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY,
			"[ResourceImage]\nfilename=" + file.filename().string() + "\n");
		list->SetGraphicsRootSignature(graphics.Get());
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetGraphicsRootDescriptorTable(1, gpu);
		DX12ModIaReplacement base, single;
		DX12CommandListExecutor draw(device, native, {}, {DrawCall::DrawIndexedInstanced, 0, 3, 1}, &base);
		const Bunny::CommandListTarget ps{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
		Require(draw.ApplySetDescriptorResourceAction(ps, L"ResourceImage") &&
			draw.mOrderedGraphicsSrvPatches && draw.mOrderedGraphicsSrvPatches->size() == 1,
			"the rebound PS table accepts a patch independently of the stale VS table");
		DX12ModIaReplacement::DrawCall firstDraw{}, secondDraw{};
		firstDraw.indexed = secondDraw.indexed = true;
		firstDraw.count = secondDraw.count = 3;
		firstDraw.preferDirectBatch = true; // This scene has no reserved direct slots or graphics PSO.
		secondDraw.orderedSrvPatches = draw.mOrderedGraphicsSrvPatches;
		DX12OrderedDrawBatch batch;
		Require(!DX12ModPrepareOrderedDrawBatch(native, base, firstDraw, secondDraw, batch),
			"a direct pair cannot fall back to a mirror containing a stale VS table");
		Require(!DX12ModApplyOrderedDrawSrvReplacement(native, base, secondDraw, &single),
			"the individual draw fallback cannot reintroduce the stale table");
		Require(draw.mVm.Evaluate(L"vs-t3->width") == -2,
			"rejecting the mirror does not mark the stale VS table as observed");
		list->SetGraphicsRootDescriptorTable(0, gpu);
		Require(DX12ModPrepareOrderedDrawBatch(native, base, firstDraw, secondDraw, batch) &&
			!batch.direct && batch.roots.size() == 2,
			"the non-strict mirror fallback resumes once both bound tables are current");
		DX12ModBindOrderedDrawBatch(native, batch, 0);
		DX12ModBindOrderedDrawBatch(native, batch, 1);
		DX12ModRestoreOrderedDrawBatch(native, batch);
		Require(DX12ModApplyOrderedDrawSrvReplacement(native, base, secondDraw, &single),
			"the individual mirror also resumes after the VS rebind");
		DX12ModRestoreDrawSrvReplacement(native, &single);
		DX12ModFlushDrawSrvReplacement(native);
		Require(draw.mVm.Evaluate(L"vs-t3->width") == 16,
			"both mirror restores preserve the new VS binding");

		// An identical heap set preserves both tables. A real A -> B -> A
		// transition invalidates them even though their old addresses fit A.
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		check(L"vs-t3->width", 16);
		check(L"ps-t3->width", 16);
		Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&alternate)));
		list->SetDescriptorHeaps(1, alternate.GetAddressOf());
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		check(L"vs-t3->width", -2);
		check(L"ps-t3->width", -2);
		DX12OrderedDrawBatch rebound;
		Require(!DX12ModPrepareOrderedDrawBatch(native, base, firstDraw, secondDraw, rebound) &&
			!DX12ModApplyOrderedDrawSrvReplacement(native, base, secondDraw, &single),
			"returning to the original heap alone cannot replay a saved patch");
		list->SetGraphicsRootDescriptorTable(1, gpu);
		Require(DX12ModPrepareOrderedDrawBatch(native, base, firstDraw, secondDraw, rebound) &&
			rebound.roots.size() == 1 && rebound.roots.front() == 1,
			"a real heap change discards the VS table, so rebinding only the PS target suffices");
		DX12ModBindOrderedDrawBatch(native, rebound, 0);
		DX12ModBindOrderedDrawBatch(native, rebound, 1);
		DX12ModRestoreOrderedDrawBatch(native, rebound);
		check(L"vs-t3->width", -2);
		check(L"ps-t3->width", 16);
	}
	const auto loadDispatch = [&](std::string_view rules, std::string_view assignments = {}) {
		std::ofstream(ini) << "[Constants]\nglobal $index=9\nglobal $member=9\nglobal $after=9\nglobal $commands=0\n"
			"global $root_index=9\nglobal $root_member=9\nglobal $selected=9\nglobal $selected_member=9\nglobal $preserved=9\n"
			"global $cleared=9\nglobal $large=9\nglobal $short=9\nglobal $table_buffer=9\n"
			"[ShaderOverrideFilter]\nhash=" << std::hex << DX12ModHashShaderBytecode(cs.CS.pShaderBytecode, cs.CS.BytecodeLength)
			<< "\nrun=CommandListFilter\npost $after=cs-t3\n[CommandListFilter]\n$index=CS-t3\n$member=cs-t3->ToCandidate\n"
			"$root_index=cs-t127\n$root_member=cs-t127->tocandidate\n" << assignments << "[ResourceImage]\nfilename=" << file.filename().string()
			<< "\n[ResourceLargeRoot]\ntype=Buffer\nstride=4\narray=128\n[ResourceShortRoot]\ntype=Buffer\nstride=4\narray=55\n"
			"[TextureOverrideRoot]\nmatch_byte_width=256\nfilter_index=26\n"
			"[TextureOverrideLarge]\nmatch_byte_width=512\nfilter_index=52\n"
			"[TextureOverrideDynamic]\nmatch_usage=dynamic\nmatch_byte_width=512\nfilter_index=52\n" << rules;
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "reload Dispatch filters");
		DX12ModRefreshRuntimeStateAfterReload();
		Require((DX12ModGetHotPathFlags() & stages) == DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, "Dispatch SRV filters enable only CS observations");
		Require(!observingGraphics(), "Dispatch replacements do not enable graphics SRV table observations");
	};
	const auto bindDispatch = [&] {
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetComputeRootSignature(compute.Get());
		list->SetComputeRootDescriptorTable(0, gpu);
		list->SetComputeRootShaderResourceView(1, buffer->GetGPUVirtualAddress() + 32);
	};
	const auto value = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
	const auto dispatch = [&](double expected, int member, double after) {
		MigotoCommandVmUtils::SetGlobal(L"$index", 99);
		MigotoCommandVmUtils::SetGlobal(L"$member", 99);
		MigotoCommandVmUtils::SetGlobal(L"$after", 99);
		list->Dispatch(3, 1, 1);
		const auto equals = [](double x, double y) { return x == y && std::signbit(x) == std::signbit(y); };
		if (!equals(value(L"$index"), expected) || value(L"$member") != member || !equals(value(L"$after"), after))
			fprintf(stderr, "Dispatch filter got %a, %g, %a expected %a, %d, %a\n",
				value(L"$index"), value(L"$member"), value(L"$after"), expected, member, after);
		Require(equals(value(L"$index"), expected) && value(L"$member") == member && equals(value(L"$after"), after),
			"Dispatch pre/post reads the live CS slot and preserves signed zero");
		Require(value(L"$commands") == 0, "Dispatch membership never executes TextureOverride commands");
	};
	list->SetPipelineState(pipeline.Get());
	bindDispatch();
	loadDispatch("[TextureOverrideImage]\nmatch_width=16\nfilter_index=0\n$commands=1\n");
	dispatch(-0.0, false, -0.0);
	bindDispatch();
	dispatch(+0.0, true, +0.0);
	Require(value(L"$root_index") == 26, "root SRV uses the full tracked allocation");
	loadDispatch("[TextureOverrideReloaded]\nmatch_width=16\nfilter_index=7.5\n"
		"[TextureOverrideDrawOnly]\nmatch_width=16\nmatch_vertex_count=3\nmatch_priority=99\nfilter_index=8\n");
	dispatch(7.5, true, 7.5);
	list->SetComputeRootDescriptorTable(0, next);
	dispatch(26, true, 26);
	list->SetComputeRootDescriptorTable(0, gpu);
	loadDispatch("[TextureOverrideFile]\nmatch_width=1\nfilter_index=11\n",
		"cs-t3=ResourceLargeRoot\n$table_buffer=cs-t3\ncs-t3=ResourceImage\n$selected=cs-t3\n$selected_member=cs-t3->tocandidate\ncs-t3=ResourceAbsent unless_null\n"
		"$preserved=cs-t3\ncs-t3=null\n$cleared=cs-t3->tocandidate\n"
		"cs-t127=ResourceLargeRoot\n$large=cs-t127\ncs-t127=ResourceShortRoot\n$short=cs-t127\nhandling=skip\n");
	bindDispatch();
	dispatch(+0.0, false, -0.0);
	Require(value(L"$selected") == 0 && !value(L"$selected_member"), "incompatible texture keeps the game view");
	list->SetComputeRootDescriptorTable(0, next);
	dispatch(26, true, -0.0);
	Require(value(L"$table_buffer") == 52, "table SRV uses the compatible structured buffer replacement");
	list->SetComputeRootDescriptorTable(0, gpu);
	D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
	nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullView.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	nullView.Texture2D.MipLevels = 1;
	auto desc = texture->GetDesc();
	desc.DepthOrArraySize = 1;
	desc.Format = nullView.Format;
	ComPtr<ID3D12Resource> expired;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&expired)));
	wrapped->CreateShaderResourceView(expired.Get(), &nullView, first);
	expired.Reset();
	dispatch(-0.0, false, -0.0);
	Require(std::signbit(value(L"$selected")) && value(L"$selected") == 0 && !value(L"$selected_member"),
		"a released resource cannot supply a replacement layout");
	wrapped->CreateShaderResourceView(nullptr, &nullView, first);
	dispatch(-0.0, false, -0.0);
	Require(value(L"$selected") == 11 && value(L"$selected_member") && value(L"$preserved") == 11 && !value(L"$cleared"),
		"a typed null accepts a compatible DDS, unless_null retains it and explicit null clears it");
	Require(value(L"$large") == 52 && value(L"$short") == 26, "root SRV replacement validates the whole remaining byte window");
	auto transient = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT);
	// Record the observation without putting a dangling reference on the native
	// list. D3D12 requires every recorded root resource to survive Close.
	DX12CommandListComputeBindingFlow::CaptureRootDescriptor(native, DX12CommandListRuntime::GetStatePtrFast(native),
		1, D3D12_ROOT_PARAMETER_TYPE_SRV, transient->GetGPUVirtualAddress() + 32, false);
	transient.Reset();
	dispatch(-0.0, false, -0.0);
	Require(std::signbit(value(L"$root_index")) && value(L"$root_index") == 0 && !value(L"$root_member"),
		"a released root SRV is unbound even when its old VA is nonzero");
	D3D12_HEAP_DESC placement{};
	placement.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	placement.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	placement.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> backing;
	Check(wrapped->CreateHeap(&placement, IID_PPV_ARGS(&backing)));
	auto placedDesc = buffer->GetDesc();
	const auto placed = [&](UINT64 bytes) {
		placedDesc.Width = bytes;
		ComPtr<ID3D12Resource> resource;
		Check(wrapped->CreatePlacedResource(backing.Get(), 0, &placedDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr, IID_PPV_ARGS(&resource)));
		return resource;
	};
	{
		auto earlier = placed(512);
		const auto srvVa = earlier->GetGPUVirtualAddress();
		// Only update the observation. Do not record a native reference to a disappearing alias.
		DX12CommandListComputeBindingFlow::CaptureRootDescriptor(native, DX12CommandListRuntime::GetStatePtrFast(native),
			1, D3D12_ROOT_PARAMETER_TYPE_SRV, srvVa + 32, false);
		const auto rootFilter = [&](float expected, float size) {
			dispatch(-0.0, false, -0.0);
			const auto actual = value(L"$root_index");
			Require(actual == expected && std::signbit(actual) == std::signbit(expected) &&
				value(L"$root_member") == (expected != 0 ? 1 : 0), "filter uses the unique live root allocation");
			check(L"cs-t127->size", size);
		};
		rootFilter(52, 512);
		auto overlapping = placed(1024);
		Require(overlapping->GetGPUVirtualAddress() == srvVa, "root SRV test needs a real placed alias");
		rootFilter(-0.0f, -2);
		earlier.Reset();
		rootFilter(+0.0f, 1024);
	}
	list->SetComputeRootShaderResourceView(1, buffer->GetGPUVirtualAddress() + 32);
	dispatch(-0.0, false, -0.0);
	Require(value(L"$root_index") == 26 && value(L"$root_member"), "rebinding a live root restores the filter");

	// Keep one SRV while two uploads change its content hash. Only the copy
	// hooks can publish these writes, since there are no texture transitions.
	desc.Width = desc.Height = desc.MipLevels = 1;
	ComPtr<ID3D12Resource> streamed;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&streamed)));
	wrapped->CreateShaderResourceView(streamed.Get(), &nullView, first);
	const auto pixelHash = [&](UINT pixel) {
		uint32_t hash = 0;
		Require(DX12TextureHashUtils::Texture2DTopMipHashFromRows(desc, reinterpret_cast<const BYTE *>(&pixel),
			sizeof(pixel), sizeof(pixel), 1, &hash), "hash one RGBA texel");
		return hash;
	};
	constexpr UINT red = 0xff0000ff, blue = 0xffff0000;
	std::ostringstream exact;
	exact << std::hex << std::setfill('0')
		<< "[TextureOverrideRed]\nhash=" << std::setw(8) << pixelHash(red) << "\nfilter_index=71\n"
		<< "[TextureOverrideBlue]\nhash=" << std::setw(8) << pixelHash(blue) << "\nfilter_index=72\n";
	loadDispatch(exact.str(), "handling=skip\n");
	Require(hashTracking() && !DX12HotPathState::NeedsGraphicsResidentDescriptorState(DX12HotPathState::HookWorkFlags),
		"CS-only exact filters track texture writes without graphics bindings");
	bindDispatch();
	dispatch(+0.0, false, +0.0);
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto writePixel = [&](UINT pixel) {
		auto upload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 512);
		Write(upload.Get(), pixel);
		D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
		dst.pResource = streamed.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.pResource = upload.Get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		device->GetCopyableFootprints(&desc, 0, 1, 0, &src.PlacedFootprint, nullptr, nullptr, nullptr);
		List producer(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		producer.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		Check(producer.list->Close());
		ID3D12CommandList *batch[]{producer.list.Get()};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		DX12ReadbackPublishReady();
	};
	writePixel(red);
	dispatch(71, true, 71);
	writePixel(blue);
	dispatch(72, true, 72);

	// The only reader is in a child reached through a phased call. Exercise
	// the same plan through prepared actions and the interpreter fallback.
	const auto loadProbe = [&](std::string_view body, UINT expected = DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, bool hash = true) {
		std::ofstream(ini) << "[Constants]\nglobal $probe=-1\n[ShaderOverrideProbe]\nhash=" << std::hex
			<< DX12ModHashShaderBytecode(cs.CS.pShaderBytecode, cs.CS.BytecodeLength)
			<< "\nhandling=skip\nrun=CommandListParent\n[CommandListParent]\n" << body << exact.str();
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"reload a Dispatch expression probe");
		DX12ModRefreshRuntimeStateAfterReload();
		Require(hashTracking() == hash && (DX12ModGetHotPathFlags() & properties) == expected,
			"a phased expression activates only the required observations and hash tracking");
	};
	loadProbe("post run=CommandListChild\n[CommandListChild]\nif cs-t3->tocandidate\npre $probe=cs-t3\nendif\n");
	bindDispatch();
	const auto originalMask = DX12RecordingVariants::Mask();
	constexpr auto interpret = static_cast<unsigned>(DX12RecordingVariants::Option::InterpretComputeActions);
	for (const auto mask : {originalMask & ~interpret, originalMask | interpret}) {
		DX12RecordingVariants::Set(mask);
		MigotoCommandVmUtils::SetGlobal(L"$probe", -1);
		list->Dispatch(1, 1, 1);
		Require(value(L"$probe") == 72, "an explicitly phased child reads the current CS filter");
	}
	DX12RecordingVariants::Set(originalMask);
	loadProbe("store=$probe, ResourceValues, cs-t3->tocandidate\n[ResourceValues]\ntype=Buffer\nformat=R32_FLOAT\ndata=0000004000008040\n");
	bindDispatch();
	list->Dispatch(1, 1, 1);
	Require(value(L"$probe") == 4, "a store index can be the sole CS filter reader");
	loadProbe("post run=CommandListChild\n[CommandListChild]\npre $probe=ps-t3->width+cs-t3\n", stages);
	bindDispatch();
	list->SetGraphicsRootSignature(graphics.Get());
	list->SetGraphicsRootDescriptorTable(1, gpu);
	list->Dispatch(1, 1, 1);
	Require(value(L"$probe") == 73, "a phased Dispatch reads both the graphics texture width and the CS filter");
	loadProbe("post run=CommandListChild\n[CommandListChild]\npre $probe=ps-t3\n", 0, false);
	loadProbe("post run=CommandListChild\n[CommandListChild]\npre $probe=ps-t3->tocandidate+cs-t3->width+vb4->stride\n",
		DX12_MOD_HOT_COMPUTE_SRV_PROPERTY | DX12_MOD_HOT_IA_PROPERTY, false);
	bindDispatch();
	const D3D12_VERTEX_BUFFER_VIEW probeVertex{buffer->GetGPUVirtualAddress() + 32, 48, 16};
	list->IASetVertexBuffers(4, 1, &probeVertex);
	list->Dispatch(1, 1, 1);
	Require(value(L"$probe") == 17, "a CS getter and IA stride do not make a graphics candidate available");
	loadProbe("post run=CommandListChild\n[CommandListChild]\npre $probe=ps-t3->width+cs-t3->width+hs-t4->tocandidate\n",
		stages, false);
	bindDispatch();
	list->SetGraphicsRootSignature(graphics.Get());
	list->SetGraphicsRootDescriptorTable(1, gpu);
	list->Dispatch(1, 1, 1);
	Require(value(L"$probe") == 2, "ordinary getters still observe both tables without texture hash tracking");

	// A CS UAV has its own register namespace, even if the game uses the same
	// index for another descriptor kind. The shader never consumes these views.
	{
		const D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
		parameters[0] = {};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[0].DescriptorTable = {1, &outputs};
		parameters[1] = {};
		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		parameters[1].Descriptor.ShaderRegister = 63;
		const auto outputRoot = root(2);
		auto outputCs = cs;
		outputCs.pRootSignature = outputRoot.Get();
		ComPtr<ID3D12PipelineState> outputPipeline;
		Check(wrapped->CreateComputePipelineState(&outputCs, IID_PPV_ARGS(&outputPipeline)));
		ComPtr<ID3D12DescriptorHeap> outputHeap;
		Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&outputHeap)));
		const auto u0 = outputHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE u1{u0.ptr + stride}, copied{source.ptr + stride};
		const auto writable = [&](D3D12_RESOURCE_DESC layout) {
			layout.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			ComPtr<ID3D12Resource> result;
			Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &layout,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&result)));
			return result;
		};
		const auto data = writable(buffer->GetDesc());
		auto counterLayout = buffer->GetDesc();
		counterLayout.Width = D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
		const auto counter = writable(counterLayout);
		const auto outputTexture = writable(texture->GetDesc());
		D3D12_UNORDERED_ACCESS_VIEW_DESC structured{};
		structured.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		structured.Buffer.FirstElement = 1;
		structured.Buffer.NumElements = 3;
		structured.Buffer.StructureByteStride = 16;
		wrapped->CreateUnorderedAccessView(data.Get(), counter.Get(), &structured, u0);
		D3D12_UNORDERED_ACCESS_VIEW_DESC slice{};
		slice.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		slice.Format = DXGI_FORMAT_R8G8B8A8_UINT;
		slice.Texture2DArray.MipSlice = 1;
		slice.Texture2DArray.FirstArraySlice = 1;
		slice.Texture2DArray.ArraySize = 1;
		wrapped->CreateUnorderedAccessView(outputTexture.Get(), nullptr, &slice, u1);
		List outputCommands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *outputList = outputCommands.list.Get();
		auto *outputNative = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(outputList));
		DX12ModIaReplacement outputReplacement;
		DX12CommandListExecutor outputExecutor(device, outputNative, {}, {}, &outputReplacement);
		const auto checkOutput = [&](const wchar_t *expression, float expected) {
			const auto actual = outputExecutor.mVm.Evaluate(expression, {});
			if (actual != expected)
				fprintf(stderr, "bound UAV %ls returned %g, expected %g\n", expression, actual, expected);
			Require(actual == expected, "UAV expression reads the observed compute output");
		};
		const auto bindOutputs = [&] {
			outputList->SetDescriptorHeaps(1, outputHeap.GetAddressOf());
			outputList->SetComputeRootSignature(outputRoot.Get());
			outputList->SetComputeRootDescriptorTable(0, outputHeap->GetGPUDescriptorHandleForHeapStart());
			outputList->SetComputeRootUnorderedAccessView(1, data->GetGPUVirtualAddress() + 32);
		};
		loadProbe("post run=CommandListChild\n[CommandListChild]\npre $probe=cs-u0->size+cs-u1->width+cs-u63->size\n",
			DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, false);
		outputList->SetPipelineState(outputPipeline.Get());
		bindOutputs();
		checkOutput(L"cs-u0->size", 256);
		checkOutput(L"CS-U0->Stride", 16);
		checkOutput(L"cs-u0->format", -1);
		checkOutput(L"cs-u0->width", -4);
		checkOutput(L"cs-t0->size", -2);
		checkOutput(L"cs-cb0->size", -2);
		checkOutput(L"cs-u1->format", DXGI_FORMAT_R8G8B8A8_UINT);
		checkOutput(L"cs-u1->width", 16);
		checkOutput(L"cs-u1->height", 8);
		checkOutput(L"cs-u1->array", 2);
		checkOutput(L"cs-u1->mips", 3);
		checkOutput(L"cs-u1->size", -3);
		checkOutput(L"cs-u1->stride", -3);
		checkOutput(L"cs-u63->size", 256);
		checkOutput(L"cs-u63->format", -1);
		checkOutput(L"cs-u63->stride", -1);
		checkOutput(L"cs-u63->array", -4);
		for (const auto mask : {originalMask & ~interpret, originalMask | interpret}) {
			DX12RecordingVariants::Set(mask);
			MigotoCommandVmUtils::SetGlobal(L"$probe", -1);
			outputList->Dispatch(1, 1, 1);
			Require(value(L"$probe") == 528, "Dispatch reads full data allocations and the texture extent");
		}
		DX12RecordingVariants::Set(originalMask);
		auto typed = structured;
		typed.Format = DXGI_FORMAT_R32_UINT;
		typed.Buffer.StructureByteStride = 0;
		wrapped->CreateUnorderedAccessView(data.Get(), nullptr, &typed, copied);
		wrapped->CopyDescriptorsSimple(1, u0, copied, heapDesc.Type);
		checkOutput(L"cs-u0->format", DXGI_FORMAT_R32_UINT);
		checkOutput(L"cs-u0->stride", -1);
		checkOutput(L"cs-u0->size", 256);
		typed.Format = DXGI_FORMAT_R32_TYPELESS;
		typed.Buffer.FirstElement = 4; // RAW offsets must be aligned to 16 bytes.
		typed.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		wrapped->CreateUnorderedAccessView(data.Get(), nullptr, &typed, u0);
		checkOutput(L"cs-u0->format", DXGI_FORMAT_R32_TYPELESS);
		checkOutput(L"cs-u0->stride", -1);
		wrapped->CreateUnorderedAccessView(nullptr, nullptr, &typed, u0);
		checkOutput(L"cs-u0->format", -2);
		auto defaultLayout = texture->GetDesc();
		defaultLayout.DepthOrArraySize = defaultLayout.MipLevels = 1;
		defaultLayout.Format = DXGI_FORMAT_R32_UINT;
		const auto single = writable(defaultLayout);
		wrapped->CreateUnorderedAccessView(single.Get(), nullptr, nullptr, u1);
		checkOutput(L"cs-u1->format", DXGI_FORMAT_R32_UINT);
		wrapped->CopyDescriptorsSimple(1, u0, copied, heapDesc.Type);
		loadProbe("cs-u0=ResourcePending\n$probe=cs-u0->size\ncs-u0=null\n$probe=$probe*10+cs-u0->size\n"
			"[ResourcePending]\ntype=Buffer\nformat=R32_UINT\narray=128\n", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, false);
		bindOutputs();
		outputList->Dispatch(1, 1, 1);
		Require(value(L"$probe") == 5118, "pending output reports assigned resource size (512) and explicit null hides the native slot without replay");
		checkOutput(L"cs-u0->size", 256);
		// A pending assignment can be inspected without executing a replay.
		// The logical result alone cannot establish which address the GPU used.
		loadProbe("cs-u63=ResourcePending\n$probe=cs-u63->size\ncs-u63=null\n$probe=$probe*10+cs-u63->size\n"
			"[ResourcePending]\ntype=Buffer\nstride=4\narray=128\n", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY, false);
		bindOutputs();
		outputList->Dispatch(1, 1, 1);
		Require(value(L"$probe") == 5118, "pending root assignments report assigned resource size (512) and mask the original without changing it");
		checkOutput(L"cs-u63->size", 256);
		reload("1", 0);
		reload("cs-u0->format || cs-u63->size", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
		checkOutput(L"cs-u0->format", -2);
		checkOutput(L"cs-u63->size", -2);
		bindOutputs();
		checkOutput(L"cs-u0->format", DXGI_FORMAT_R32_UINT);
		checkOutput(L"cs-u63->size", 256);
		// Changing the heap invalidates table arguments, including after switching
		// back. Root GPU addresses remain independently observable.
		outputList->SetDescriptorHeaps(1, heap.GetAddressOf());
		checkOutput(L"cs-u0->size", -2);
		checkOutput(L"cs-u63->size", 256);
		outputList->SetDescriptorHeaps(1, outputHeap.GetAddressOf());
		checkOutput(L"cs-u0->size", -2);
		outputList->SetComputeRootDescriptorTable(0, outputHeap->GetGPUDescriptorHandleForHeapStart());
		checkOutput(L"cs-u0->size", 256);
		outputList->SetPipelineState(pipeline.Get());
		outputList->SetComputeRootSignature(compute.Get());
		checkOutput(L"cs-u0->size", -2);
		checkOutput(L"cs-u63->size", -2);
		outputList->SetPipelineState(outputPipeline.Get());
		outputList->SetComputeRootSignature(outputRoot.Get());
		checkOutput(L"cs-u0->size", -2);
		checkOutput(L"cs-u63->size", -2);
		bindOutputs();
		checkOutput(L"cs-u0->size", 256);
		checkOutput(L"cs-u63->size", 256);
		D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
		args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
		args[0].UnorderedAccessView.RootParameterIndex = 1;
		args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{24, 2, args, 0};
		ComPtr<ID3D12CommandSignature> signature;
		Check(wrapped->CreateCommandSignature(&signatureDesc, outputRoot.Get(), IID_PPV_ARGS(&signature)));
		const auto arguments = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 24);
		const UINT64 payload[]{data->GetGPUVirtualAddress(), 0, 0};
		void *mapped = nullptr;
		Check(arguments->Map(0, nullptr, &mapped));
		memcpy(mapped, payload, sizeof(payload));
		arguments->Unmap(0, nullptr);
		outputList->ExecuteIndirect(signature.Get(), 1, arguments.Get(), 0, nullptr, 0);
		checkOutput(L"cs-u63->size", -2);
		checkOutput(L"cs-u0->size", 256);
		outputList->SetComputeRootUnorderedAccessView(1, data->GetGPUVirtualAddress() + 32);
		checkOutput(L"cs-u63->size", 256);
		// Only the observation sees this temporary root. A recorded GPU address
		// must remain valid through Close, even on a list never submitted.
		auto temporary = writable(buffer->GetDesc());
		wrapped->CreateUnorderedAccessView(temporary.Get(), nullptr, &typed, u0);
		DX12CommandListComputeBindingFlow::CaptureRootDescriptor(outputNative, DX12CommandListRuntime::GetStatePtrFast(outputNative),
			1, D3D12_ROOT_PARAMETER_TYPE_UAV, temporary->GetGPUVirtualAddress() + 32, false);
		checkOutput(L"cs-u0->size", 256);
		checkOutput(L"cs-u63->size", 256);
		temporary.Reset();
		checkOutput(L"cs-u0->size", -2);
		checkOutput(L"cs-u63->format", -2);
		wrapped->CopyDescriptorsSimple(1, u0, copied, heapDesc.Type);
		Check(outputList->Close());
	}

	wrapped->CopyDescriptorsSimple(1, first, source, heapDesc.Type);
	std::filesystem::remove(file);
	reload("gs-cb13->size || cs-cb13->offset", stages);
	Require(!hashTracking(), "reloading CBV getters retires copy tracking");
	const D3D12_DESCRIPTOR_RANGE cbRange{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 11, 0, 0};
	parameters[0] = {};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {1, &cbRange};
	parameters[1] = {};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[1].Descriptor.ShaderRegister = 13;
	const auto cbRoot = root(2);
	ComPtr<ID3D12DescriptorHeap> cbHeap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&cbHeap)));
	const auto cbFirst = cbHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE cbSecond{cbFirst.ptr + stride};
	const auto cbTable = cbHeap->GetGPUDescriptorHandleForHeapStart();
	list->SetDescriptorHeaps(1, cbHeap.GetAddressOf());
	list->SetGraphicsRootSignature(cbRoot.Get());
	list->SetComputeRootSignature(cbRoot.Get());
	const auto largeCb = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 131072);
	const auto va = largeCb->GetGPUVirtualAddress();
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cb{va + 256, 512}, rebound{va + 512, 256};
	wrapped->CreateConstantBufferView(&cb, cbFirst);
	wrapped->CreateConstantBufferView(nullptr, cbSecond);
	list->SetGraphicsRootDescriptorTable(0, cbTable);
	list->SetComputeRootDescriptorTable(0, cbTable);
	check(L"HS-CB11->SIZE", 512);
	check(L"ds-cb11->offset", 256);
	check(L"cs-cb12->offset", -2);
	check(L"ps-cb13->size", -2);
	list->SetGraphicsRootConstantBufferView(1, va + 256);
	list->SetComputeRootConstantBufferView(1, va + 131072 - 512);
	check(L"vs-cb13->size", 65536);
	check(L"cs-cb13->size", 512);
	check(L"gs-cb13->offset", 256);
	check(L"cs-cb13->offset", 130560);
	wrapped->CreateConstantBufferView(&rebound, source);
	wrapped->CopyDescriptorsSimple(1, cbFirst, source, heapDesc.Type);
	check(L"cs-cb11->size", 256);
	check(L"ps-cb11->offset", 512);
	wrapped->CreateConstantBufferView(nullptr, cbFirst);
	check(L"cs-cb11->size", -2);
	check(L"ps-cb11->offset", -2);
	reload("1", 0);
	list->SetComputeRootConstantBufferView(1, va);
	reload("cs-cb13->size", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	check(L"cs-cb13->size", -2);
	list->SetComputeRootSignature(cbRoot.Get());
	list->SetComputeRootConstantBufferView(1, va);
	check(L"cs-cb13->size", 65536);

	auto original = placed(1024);
	const auto placedVa = original->GetGPUVirtualAddress();
	list->SetComputeRootConstantBufferView(1, placedVa + 256);
	check(L"cs-cb13->size", 768);
	auto alias = placed(512);
	Require(alias->GetGPUVirtualAddress() == placedVa, "two real CBV allocations reuse the same VA");
	check(L"cs-cb13->size", -2);
	original.Reset();
	check(L"cs-cb13->offset", 256);
	check(L"cs-cb13->size", 256);
	list->SetComputeRootConstantBufferView(1, va);
	reload("vb32->stride", 0);
	reload("ib->offset || VB31->size", DX12_MOD_HOT_IA_PROPERTY);
	check(L"vb31->size", -2);
	check(L"ib->format", -2);
	const D3D12_VERTEX_BUFFER_VIEW vertex{buffer->GetGPUVirtualAddress() + 32, 48, 16};
	const D3D12_INDEX_BUFFER_VIEW index{buffer->GetGPUVirtualAddress() + 8, 14, DXGI_FORMAT_R16_UINT};
	list->IASetVertexBuffers(31, 1, &vertex);
	list->IASetIndexBuffer(&index);
	executor.mVm.call.FirstVertex = 2;
	executor.mVm.call.FirstIndex = 3;
	check(L"VB31->stride", 16);
	check(L"vb31->width", -4);
	check(L"vb31->format", -1);
	check(L"vb31->size", 256);
	check(L"vb31->offset", 64);
	check(L"ib->format", DXGI_FORMAT_R16_UINT);
	check(L"ib->stride", 2);
	check(L"ib->offset", 14);
	check(L"ib->size", 256);
	executor.mVm.call.FirstVertex = UINT_MAX;
	check(L"vb31->offset", 16);
	const D3D12_INDEX_BUFFER_VIEW wide{buffer->GetGPUVirtualAddress() + 4, 64, DXGI_FORMAT_R32_UINT};
	list->IASetIndexBuffer(&wide);
	check(L"IB->offset", 16);
	check(L"IB->stride", 4);
	{
		DX12ModIaReplacement planned;
		DX12CommandListExecutor mod(device, native, {}, executor.mVm.call, &planned);
		mod.AppendResourceViews(L"ResourceLargeRoot", {{31, L"ResourceTailRoot"}});
		Require(planned.hasIndexBuffer && planned.indexBuffer.SizeInBytes == 512 &&
			planned.vertexBufferStartSlot == 31 && planned.vertexBuffers.front().SizeInBytes == 224,
			"the replacement plan contains the selected Mod allocations");
		Require(mod.mVm.Evaluate(L"ib->size", {}) == 512 && mod.mVm.Evaluate(L"vb31->size", {}) == 224 &&
			mod.mVm.Evaluate(L"vb31->stride", {}) == 4 && mod.mVm.Evaluate(L"ib->offset", {}) == 12,
			"IA properties follow the assigned allocation before it reaches the game draw");
		mod.AppendResourceViews(L"ResourceMissing", {{31, L"ResourceMissing"}});
		Require(mod.mVm.Evaluate(L"ib->size", {}) == 512 && mod.mVm.Evaluate(L"vb31->size", {}) == 224,
			"failed assignments leave the preceding views visible");
	}
	reload("1", 0);
	const D3D12_VERTEX_BUFFER_VIEW empty{};
	list->IASetVertexBuffers(31, 1, &empty);
	reload("vb0->size || ib->format", DX12_MOD_HOT_IA_PROPERTY);
	check(L"vb31->stride", -2);
	check(L"ib->format", -2);
	list->IASetIndexBuffer(&wide);
	check(L"ib->format", DXGI_FORMAT_R32_UINT);
	list->IASetVertexBuffers(0, 1, &vertex);
	check(L"vb0->stride", 16);
	check(L"vb31->stride", -2);
	list->IASetIndexBuffer(nullptr);
	check(L"ib->offset", -2);
	list->IASetVertexBuffers(0, 1, &empty);
	check(L"vb0->size", -2);
	Check(list->Close());
	reload("1", 0);
	reload("cs-t3->format", DX12_MOD_HOT_COMPUTE_SRV_PROPERTY);
	List reloaded(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *after = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(reloaded.list.Get()));
	DX12CommandListExecutor nextExecutor(device, after, {}, {}, &replacement);
	const auto current = [&] { return nextExecutor.mVm.Evaluate(L"cs-t3->format", {}); };
	Require(current() == -2, "a new recording after F10 starts with an empty compute slot");
	reloaded.list->SetDescriptorHeaps(1, heap.GetAddressOf());
	reloaded.list->SetComputeRootSignature(compute.Get());
	reloaded.list->SetComputeRootDescriptorTable(0, gpu);
	Require(current() == static_cast<float>(DXGI_FORMAT_R8G8B8A8_UINT), "the same cached expression reads the rebound SRV after F10");
	Check(reloaded.list->Close());

	// NativePaletteViews=1 (standard v3 fast mode): verify lightweight Texture2D SRV
	// property inspection for dynamic texture slot classification (ZZZ 3.x fingerprints).
	{
		Bunny::IniDocument paletteGates, defaultGates;
		Require(paletteGates.Parse(L"[DX12Gates]\ndescriptor_native_palette_views=1\n") && defaultGates.Parse(L""),
			"parse NativePaletteViews stage gates for SRV property test");
		DX12StageGates::Configure(paletteGates, false);
		Require(DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) && !DX12StageGates::CompleteLogicalViews(),
			"NativePaletteViews mode active without full logical view mirror");

		reload("1", 0);
		reload("ps-t3->format || ps-t4->width || ps-t5->height || ps-t6->mips || ps-t7->format",
			DX12_MOD_HOT_GRAPHICS_SRV_PROPERTY);

		const D3D12_DESCRIPTOR_RANGE zzzRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 3, 0, 0};
		D3D12_ROOT_PARAMETER zzzParam{};
		zzzParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		zzzParam.DescriptorTable = {1, &zzzRange};
		zzzParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		const D3D12_ROOT_SIGNATURE_DESC zzzRootDesc{1, &zzzParam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
		ComPtr<ID3DBlob> zzzEncoded;
		ComPtr<ID3D12RootSignature> zzzRoot;
		Check(D3D12SerializeRootSignature(&zzzRootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &zzzEncoded, nullptr));
		Check(wrapped->CreateRootSignature(0, zzzEncoded->GetBufferPointer(), zzzEncoded->GetBufferSize(), IID_PPV_ARGS(&zzzRoot)));

		const D3D12_DESCRIPTOR_HEAP_DESC zzzHeapDesc{
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		ComPtr<ID3D12DescriptorHeap> zzzHeap;
		Check(wrapped->CreateDescriptorHeap(&zzzHeapDesc, IID_PPV_ARGS(&zzzHeap)));
		const auto zzzCpuStart = zzzHeap->GetCPUDescriptorHandleForHeapStart();
		const auto zzzGpuStart = zzzHeap->GetGPUDescriptorHandleForHeapStart();

		const NativePaletteSlotSpec specs[5] = {
			{DXGI_FORMAT_BC7_UNORM_SRGB, 256, 256, 0},    // t3: Diffuse (MipLevels=0 -> full chain = 9)
			{DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, 9},    // t4: Body NormalMap
			{DXGI_FORMAT_R16G16B16A16_FLOAT, 128, 128, 8},// t5: Face NormalMap
			{DXGI_FORMAT_BC6H_UF16, 256, 256, 9},         // t6: LightMap
			{DXGI_FORMAT_BC7_UNORM, 256, 256, 9},         // t7: MaterialMap
		};
		ComPtr<ID3D12Resource> zzzTextures[5];
		for (UINT i = 0; i < 5; ++i) {
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = specs[i].width;
			desc.Height = specs[i].height;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = specs[i].mips;
			desc.Format = specs[i].format;
			desc.SampleDesc.Count = 1;
			Check(wrapped->CreateCommittedResource(
				&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&zzzTextures[i])));
			const D3D12_CPU_DESCRIPTOR_HANDLE slotHandle{zzzCpuStart.ptr + SIZE_T(i) * stride};
			wrapped->CreateShaderResourceView(zzzTextures[i].Get(), nullptr, slotHandle);
		}

		List paletteList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *paletteCmd = paletteList.list.Get();
		auto *paletteNative = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(paletteCmd));
		paletteCmd->SetDescriptorHeaps(1, zzzHeap.GetAddressOf());
		paletteCmd->SetGraphicsRootSignature(zzzRoot.Get());
		paletteCmd->SetGraphicsRootDescriptorTable(0, zzzGpuStart);

		DX12CommandListExecutor paletteExec(device, paletteNative, {}, {}, &replacement);
		const auto checkPalette = [&](const wchar_t *expr, float expected) {
			const auto val = paletteExec.mVm.Evaluate(expr, {});
			if (val != expected)
				fprintf(stderr, "NativePaletteViews getter %ls returned %g, expected %g\n", expr, val, expected);
			Require(val == expected, "NativePaletteViews SRV property reads lightweight Texture2D metadata");
		};
		checkPalette(L"ps-t3->format", DXGI_FORMAT_BC7_UNORM_SRGB);
		checkPalette(L"ps-t3->width", 256);
		checkPalette(L"ps-t3->height", 256);
		checkPalette(L"ps-t3->mips", 9);
		Require(paletteExec.mVm.Evaluate(L"@ps-t3", {}) != 0.0,
			"NativePaletteViews SRV property returns nonzero resource identity");
		Require(paletteExec.mVm.Evaluate(L"ps-t3->BindFlags", {}) != 0.0,
			"NativePaletteViews SRV property returns inferred bind flags");
		checkPalette(L"ps-t4->format", DXGI_FORMAT_R8G8B8A8_UNORM);
		checkPalette(L"ps-t4->width == ps-t4->height && ps-t4->width >= 128 && ps-t4->mips >= 8", 1);
		checkPalette(L"ps-t5->format", DXGI_FORMAT_R16G16B16A16_FLOAT);
		checkPalette(L"ps-t5->width", 128);
		checkPalette(L"ps-t5->mips", 8);
		checkPalette(L"ps-t6->format", DXGI_FORMAT_BC6H_UF16);
		checkPalette(L"ps-t7->format", DXGI_FORMAT_BC7_UNORM);
		checkPalette(L"ps-t8->format", -2);
		Check(paletteCmd->Close());

		DX12StageGates::Configure(defaultGates, false);
	}

	reload("1", 0);
	std::filesystem::remove(ini);
}

void TestBoundSrvFormats(ID3D12Device *device)
{
	const auto ini = std::filesystem::current_path() / (L"bound-srv-formats-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	constexpr UINT stages = DX12_MOD_HOT_GRAPHICS_SRV_FORMAT | DX12_MOD_HOT_COMPUTE_SRV_FORMAT;
	const auto reload = [&](std::string_view condition, UINT expected) {
		std::ofstream(ini) << "[ShaderOverrideBoundFormats]\nhash=0123456789abcdef\nrun=commandlistFORMAT\n"
			"[CommandListFormat]\nif " << condition << "\nhandling=skip\nendif\n"
			"[CommandListUnused]\nif cs-t0->format || ps-t0->format\nhandling=skip\nendif\n";
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load bound SRV format conditions");
		DX12ModRefreshRuntimeStateAfterReload();
		const auto actual = DX12ModGetHotPathFlags() & stages;
		if (actual != expected)
			fprintf(stderr, "getter condition %.*s activated flags %x, expected %x\n", static_cast<int>(condition.size()), condition.data(), actual, expected);
		Require(actual == expected, "only reachable, valid slot expressions request stage tracking");
	};
	reload("ps-t128->format", 0);
	reload("xs-t3->format", 0);
	reload("gs-t128->format", 0);
	for (const auto *getter : {"vs-t3->format", "HS-T3->format", "ds-t3->format", "gs-t3->format"})
		reload(getter, DX12_MOD_HOT_GRAPHICS_SRV_FORMAT);
	reload("ps-t3->format", DX12_MOD_HOT_GRAPHICS_SRV_FORMAT);
	reload("cs-t127->format", DX12_MOD_HOT_COMPUTE_SRV_FORMAT);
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
	parameters[1] = {};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	parameters[1].Descriptor.ShaderRegister = 127;
	const auto compute = root(2);
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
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
	image.Width = image.Height = image.DepthOrArraySize = image.MipLevels = image.SampleDesc.Count = 1;
	image.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
	ComPtr<ID3D12Resource> texture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)));
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R8G8B8A8_UINT;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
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
	image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	ComPtr<ID3D12Resource> typedTexture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&typedTexture)));
	wrapped->CreateShaderResourceView(typedTexture.Get(), nullptr, second);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UNORM);
	typedTexture.Reset();
	check(L"cs-t3->format", -2);
	const auto buffer = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT);
	view = {};
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = 4;
	view.Format = DXGI_FORMAT_R32_FLOAT;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"cs-t3->format", DXGI_FORMAT_R32_FLOAT);
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"cs-t3->format", DXGI_FORMAT_R32_TYPELESS);
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
	view.Format = DXGI_FORMAT_UNKNOWN;
	view.Buffer.StructureByteStride = 4;
	wrapped->CreateShaderResourceView(buffer.Get(), &view, second);
	check(L"ps-t3->format", -1);
	check(L"cs-t127->format", -2);
	list->SetComputeRootShaderResourceView(1, buffer->GetGPUVirtualAddress());
	check(L"cs-t127->format", -1);
	const auto samples = GetExpressionRandomSampleCount();
	check(L"ps-t128->format + random(1)", 0);
	Require(GetExpressionRandomSampleCount() == samples, "invalid register rejected before sampling");
	MigotoCommandVmUtils::ExpressionContext setting;
	setting.iniEvaluation = MigotoCommandVmUtils::IniEvaluation::Setting;
	Require(!MigotoCommandVmUtils::ExpressionParser::ValidSyntax(L"cs-t1->format", setting), "a static setting has no bound descriptor");
	// F10 may run while this same game list is open. Its diagnostic state predates
	// the binding to the first view made while neither getter was tracking.
	reload("1", 0);
	list->SetComputeRootDescriptorTable(0, gpu);
	reload("cs-t3->format", DX12_MOD_HOT_COMPUTE_SRV_FORMAT);
	check(L"cs-t3->format", -2);
	list->SetDescriptorHeaps(1, heap.GetAddressOf());
	list->SetComputeRootSignature(compute.Get());
	list->SetComputeRootDescriptorTable(0, gpu);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	reload("cs-t3->format == DXGI_FORMAT_R8G8B8A8_UINT", DX12_MOD_HOT_COMPUTE_SRV_FORMAT);
	check(L"cs-t3->format", DXGI_FORMAT_R8G8B8A8_UINT);
	Check(list->Close());
	reload("1", 0);
	reload("cs-t3->format", DX12_MOD_HOT_COMPUTE_SRV_FORMAT);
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
	reload("1", 0);
	std::filesystem::remove(ini);
}

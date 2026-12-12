enum class LinePsoForm { Traditional, DefaultStream, Raster, Raster1, Raster2 };

template<class DrawLine>
void TestGameLineRasterization(ID3D12Device *device, ID3D12Device2 *streamDevice,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &caller, const std::filesystem::path &ini,
	const D3D12_FEATURE_DATA_D3D12_OPTIONS16 &bias, const D3D12_FEATURE_DATA_D3D12_OPTIONS19 &options,
	DrawLine draw)
{
	using Mode = D3D12_LINE_RASTERIZATION_MODE;
	constexpr Mode aliased = D3D12_LINE_RASTERIZATION_MODE_ALIASED, alpha = D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED,
		wide = D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE, narrow = D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW;
	// Exercise the conversion even on drivers that cannot create a rasterizer2 PSO.
	for (auto mode : {aliased, alpha, wide, narrow}) {
		D3D12_RASTERIZER_DESC raster{};
		dx12stream::ReadLegacyLineSettings(mode, raster);
		Require(bool(raster.MultisampleEnable) == (mode == wide || mode == narrow) &&
			bool(raster.AntialiasedLineEnable) == (mode == alpha) && dx12stream::MergeLineMode(mode, raster, false) == mode,
			"canonical line bits preserve every rasterizer2 mode when no key was supplied");
		raster.AntialiasedLineEnable = TRUE;
		Require(dx12stream::MergeLineMode(mode, raster, false) == (mode == narrow || mode == wide ? mode : alpha),
			"AA alone preserves either quadrilateral mode");
		raster.MultisampleEnable = TRUE;
		Require(dx12stream::MergeLineMode(mode, raster, true) == wide, "explicit multisampling takes precedence over AA");
		raster.MultisampleEnable = FALSE;
		Require(dx12stream::MergeLineMode(mode, raster, true) == alpha, "disabling multisampling reveals the merged AA bit");
	}
	const std::string vs = "float4 main(uint i:SV_VertexID):SV_Position{return float4(i?1:-1,i?.95:-.95,0,1);}";
	const std::string ps = "float4 main():SV_Target{return float4(1,0,0,1);}";
	std::ofstream(ini.parent_path() / "line-mode.hlsl") << vs;
	ComPtr<ID3DBlob> lineVs, redPs;
	Check(D3DCompile(vs.data(), vs.size(), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &lineVs, nullptr));
	Check(D3DCompile(ps.data(), ps.size(), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &redPs, nullptr));
	const auto make = [&](LinePsoForm form, Mode mode, bool maskedAlpha, bool native) {
		auto desc = caller;
		desc.SampleDesc = {4, 0};
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
		desc.RasterizerState.MultisampleEnable = mode == wide || mode == narrow;
		desc.RasterizerState.AntialiasedLineEnable = mode == alpha || maskedAlpha;
		if (native) {
			desc.VS = {lineVs->GetBufferPointer(), lineVs->GetBufferSize()};
			desc.PS = {redPs->GetBufferPointer(), redPs->GetBufferSize()};
		}
		ComPtr<ID3D12PipelineState> pso;
		if (form == LinePsoForm::Traditional) {
			Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
			return pso;
		}
		dx12stream::Layout layout(nullptr);
		std::vector<std::byte> bytes;
		layout.Write(bytes, dx12stream::Root, desc.pRootSignature, true);
		layout.Write(bytes, dx12stream::VS, desc.VS, true);
		layout.Write(bytes, dx12stream::PS, desc.PS, true);
		layout.Write(bytes, dx12stream::Topology, desc.PrimitiveTopologyType, true);
		layout.Write(bytes, dx12stream::Targets, D3D12_RT_FORMAT_ARRAY{{desc.RTVFormats[0]}, 1}, true);
		layout.Write(bytes, dx12stream::Samples, desc.SampleDesc, true);
		if (form == LinePsoForm::Raster)
			layout.Write(bytes, dx12stream::Raster, desc.RasterizerState, true);
		else if (form == LinePsoForm::Raster1) {
			D3D12_RASTERIZER_DESC1 raster{};
			raster.FillMode = D3D12_FILL_MODE_SOLID;
			raster.CullMode = D3D12_CULL_MODE_NONE;
			raster.DepthClipEnable = TRUE;
			raster.MultisampleEnable = desc.RasterizerState.MultisampleEnable;
			raster.AntialiasedLineEnable = desc.RasterizerState.AntialiasedLineEnable;
			layout.Write(bytes, dx12stream::Raster1, raster, true);
		} else if (form == LinePsoForm::Raster2) {
			D3D12_RASTERIZER_DESC2 raster{};
			raster.FillMode = D3D12_FILL_MODE_SOLID;
			raster.CullMode = D3D12_CULL_MODE_NONE;
			raster.DepthClipEnable = TRUE;
			raster.LineRasterizationMode = mode;
			layout.Write(bytes, dx12stream::Raster2, raster, true);
		}
		const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(), bytes.data()};
		Check(streamDevice->CreatePipelineState(&stream, IID_PPV_ARGS(&pso)));
		return pso;
	};
	LoadPresentFixture(ini, "", DX12ModLoadReason::UserReload);
	const auto reference = [&](Mode mode) {
		return draw(make(mode == narrow ? LinePsoForm::Raster2 : LinePsoForm::Traditional, mode, false, true).Get());
	};
	const auto widePixels = reference(wide);
	const auto pixels = std::array{reference(aliased), reference(alpha), widePixels,
		options.RasterizerDesc2Supported && options.NarrowQuadrilateralLinesSupported ? reference(narrow) : widePixels};
	Require(pixels[aliased] != pixels[wide], "the native 4x line reference distinguishes aliased and quadrilateral coverage");
	const auto check = [&](LinePsoForm form, Mode source, bool maskedAlpha, Mode expected, const char *settings) {
		std::ostringstream config;
		config << "global $line=1\n[ShaderOverrideLine]\nhash=" << std::hex
			<< DX12ModHashShaderBytecode(caller.PS.pShaderBytecode, caller.PS.BytecodeLength)
			<< "\npost run=CustomShaderLine\n[CustomShaderLine]\nvs=line-mode.hlsl\nps=pre.hlsl\n"
			<< settings << "post draw=2,0\n";
		LoadPresentFixture(ini, config.str(), DX12ModLoadReason::UserReload);
		const auto pso = make(form, source, maskedAlpha, false);
		const auto actual = draw(pso.Get());
		if (actual != pixels[expected]) {
			const auto elements = gCustomShaderElementSnapshot.load();
			const auto element = std::find_if(elements->begin(), elements->end(), [](const auto &entry) {
				return !_wcsicmp(entry.first.c_str(), L"CustomShaderLine");
			});
			const bool body = element != elements->end() && element->second.gameDrawBody;
			fprintf(stderr, "line form=%d source=%d expected=%d body=%d: expected/actual", int(form), int(source), int(expected), body);
			for (size_t i = 0; i < actual.size(); ++i)
				fprintf(stderr, " %08x/%08x", pixels[expected][i], actual[i]);
			fprintf(stderr, "\n");
		}
		Require(actual == pixels[expected],
			"the injected line matches the native PSO selected by the merged line settings");
	};
	for (auto form : {LinePsoForm::Traditional, LinePsoForm::Raster, LinePsoForm::Raster1, LinePsoForm::Raster2}) {
		if ((form == LinePsoForm::Raster1 && !bias.DynamicDepthBiasSupported) ||
			(form == LinePsoForm::Raster2 && !options.RasterizerDesc2Supported))
			continue;
		check(form, alpha, false, alpha, "multisample_enable=invalid\nmultisample_enable=on\n");
		check(form, aliased, false, wide, "multisample_enable=$line\nantialiased_line_enable=true\n");
		check(form, wide, true, form == LinePsoForm::Raster2 ? aliased : alpha, "multisample_enable=false\n");
		check(form, alpha, false, aliased, "antialiased_line_enable=\nantialiased_line_enable=off\nantialiased_line_enable=on\n");
	}
	check(LinePsoForm::DefaultStream, aliased, false, alpha, "antialiased_line_enable=on\n");
	if (options.RasterizerDesc2Supported && options.NarrowQuadrilateralLinesSupported) {
		Require(pixels[narrow] != pixels[wide], "the native test line distinguishes wide and narrow coverage");
		check(LinePsoForm::Raster2, narrow, false, narrow, "");
		check(LinePsoForm::Raster2, narrow, false, narrow, "antialiased_line_enable=on\n");
		check(LinePsoForm::Raster2, narrow, false, wide, "multisample_enable=on\n");
		check(LinePsoForm::Raster2, narrow, false, alpha, "multisample_enable=off\nantialiased_line_enable=on\n");
	}
	std::printf("Line rasterizer1=%d rasterizer2=%d narrow=%d\n", !!bias.DynamicDepthBiasSupported,
		!!options.RasterizerDesc2Supported, !!options.NarrowQuadrilateralLinesSupported);
}

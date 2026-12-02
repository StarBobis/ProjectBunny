void test_graphics_window_cases(bool optionalIndices)
{
    using namespace migoto::tests;
    IniParameterStateScope state;
    AuditConfigScope config;
    BatchDevice device;
    IniParameterDeviceResources resources(device);
    const auto dir = config.config.parent_path() / ("auto-geometry-" + std::to_string(GetCurrentProcessId()));
    require_batch(std::filesystem::create_directory(dir), "auto geometry: exclusive fixture directory");
    std::ofstream(dir / "auto-window-vs.hlsl") << geometryAutoVertexShader;
    std::ofstream(dir / "auto-window-ps.hlsl") << geometryAutoPixelShader;

    ComPtr<ID3DBlob> vsCode, psCode;
    require_batch(SUCCEEDED(D3DCompile(geometryAutoVertexShader, sizeof(geometryAutoVertexShader) - 1,
        nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsCode, nullptr)), "auto geometry: compile vertex shader");
    require_batch(SUCCEEDED(D3DCompile(geometryAutoPixelShader, sizeof(geometryAutoPixelShader) - 1,
        nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psCode, nullptr)), "auto geometry: compile pixel shader");
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    const D3D11_INPUT_ELEMENT_DESC elements[]{
        {"VALUE", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TAG", 0, DXGI_FORMAT_R32_UINT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    require_batch(SUCCEEDED(device.native->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) &&
        SUCCEEDED(device.native->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) &&
        SUCCEEDED(device.native->CreateInputLayout(elements, ARRAYSIZE(elements), vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout)),
        "auto geometry: create native pipeline");
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = true;
    ComPtr<ID3D11RasterizerState> rasterState;
    require_batch(SUCCEEDED(device.native->CreateRasterizerState(&raster, &rasterState)), "auto geometry: disable culling");
    device.context->RSSetState(rasterState.Get());
    device.context->IASetInputLayout(layout.Get());
    device.context->VSSetShader(vs.Get(), nullptr, 0);
    device.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Texture2D> target, staging;
    auto rtv = bind_graphics_audit_target(device, target);
    D3D11_TEXTURE2D_DESC stagingDesc{};
    target->GetDesc(&stagingDesc);
    stagingDesc.BindFlags = 0;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    require_batch(SUCCEEDED(device.native->CreateTexture2D(&stagingDesc, nullptr, &staging)), "auto geometry: create readback");
    const auto readPixel = [&]() {
        device.context->CopyResource(staging.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        require_batch(SUCCEEDED(device.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "auto geometry: map WARP pixel");
        UINT pixel;
        std::memcpy(&pixel, mapped.pData, sizeof(pixel));
        device.context->Unmap(staging.Get(), 0);
        return pixel;
    };
    const auto makeInput = [&](const void* data, UINT bytes, UINT flags) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = bytes;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = flags;
        const D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
        ComPtr<ID3D11Buffer> result;
        require_batch(SUCCEEDED(device.native->CreateBuffer(&desc, &initial, &result)), "auto geometry: create IA buffer");
        return result;
    };
    const UINT vertexData[]{199, 11, 11, 11, 22, 22, 22};
    const UINT instanceData[]{10, 20, 30, 40, 50, 60, 70};
    const UINT16 gameIndexData[]{3, 3, 0, 1, 2};
    const UINT modVertexData[]{33, 33, 33, 44, 44, 44};
    const UINT modIndexData[]{3, 4, 5};
    auto instances = makeInput(instanceData, sizeof(instanceData), D3D11_BIND_VERTEX_BUFFER);
    auto gameIndices = makeInput(gameIndexData, sizeof(gameIndexData), D3D11_BIND_INDEX_BUFFER);
    auto modVertices = makeInput(modVertexData, sizeof(modVertexData), D3D11_BIND_VERTEX_BUFFER);
    auto modIndices = makeInput(modIndexData, sizeof(modIndexData), D3D11_BIND_INDEX_BUFFER);
    const UINT stride = sizeof(UINT), zero = 0, offset = 4;
    device.context->IASetVertexBuffers(1, 1, instances.GetAddressOf(), &stride, &zero);
    constexpr uint64_t psHash = 0x374470c100000004ULL;
    if (optionalIndices) {
        std::ofstream(dir / "empty-optional.ib", std::ios::binary).close();
        config.load(OptionalIndexIni(psHash, dir.filename().string() + "/").c_str(), 0, true);
        device.wrapper->InitIniParams();
        auto& commands = G->mShaderOverrideMap.at(psHash);
        auto vertices = makeInput(vertexData, sizeof(vertexData), D3D11_BIND_VERTEX_BUFFER);
        device.context->IASetVertexBuffers(0, 1, vertices.GetAddressOf(), &stride, &offset);
        for (unsigned x = 0; x < optionalIndexPixels.size(); ++x) {
            const float clear[4]{};
            device.context->ClearRenderTargetView(rtv.Get(), clear);
            device.context->IASetIndexBuffer(gameIndices.Get(), DXGI_FORMAT_R16_UINT, offset);
            command_list_globals.at(L"$x").fval = static_cast<float>(x);
            DrawCallInfo call;
            call.InstanceCount = 1;
            RunCommandList(device.device, device.wrapper.get(), &commands.command_list, &call, false);
            RunCommandList(device.device, device.wrapper.get(), &commands.post_command_list, &call, true);
            const UINT actual = readPixel();
            if (actual != optionalIndexPixels[x])
                std::fprintf(stderr, "optional index x=%u got %08x expected %08x\n", x, actual, optionalIndexPixels[x]);
            require_batch(actual == optionalIndexPixels[x], "optional index: null sources preserve the current indexed draw");
        }
        config.load("", 0, true);
        std::filesystem::remove_all(dir);
        return;
    }
    config.load(GeometryAutoWindowIni(psHash, dir.filename().string() + "/").c_str(), 0, true);
    device.wrapper->InitIniParams();
    auto& override = G->mShaderOverrideMap.at(psHash);
    constexpr std::array<UINT, 9> expected{
        0, 0x0b01010a, 0x2c02010a, 0, 0x0b01010a, 0x1602013c, 0x16020246, 0x16020214, 0};
    for (bool zeroInstances : {false, true}) {
        for (unsigned x = 0; x < geometryAutoCases.size(); ++x) {
            const auto& row = geometryAutoCases[x];
            auto gameVertices = makeInput(vertexData, offset + row.vertexBytes, D3D11_BIND_VERTEX_BUFFER);
            const UINT instanceCount = zeroInstances ? 0 : row.callerInstances;
            const auto resetInputs = [&]() {
                const float clear[4]{};
                device.context->ClearRenderTargetView(rtv.Get(), clear);
                device.context->IASetVertexBuffers(0, 1, gameVertices.GetAddressOf(), &stride, &offset);
                device.context->IASetIndexBuffer(gameIndices.Get(), DXGI_FORMAT_R16_UINT, offset);
            };
            resetInputs();
            if (row.verticesOrIndices) {
                if (x == 2)
                    device.context->IASetVertexBuffers(0, 1, modVertices.GetAddressOf(), &stride, &zero);
                if (x >= 5)
                    device.context->IASetIndexBuffer(modIndices.Get(), DXGI_FORMAT_R32_UINT, 0);
                if (x < 4)
                    device.context->Draw(row.verticesOrIndices, 0);
                else if (x == 4)
                    device.context->DrawIndexed(row.verticesOrIndices, 0, 0);
                else
                    device.context->DrawIndexedInstanced(row.verticesOrIndices, instanceCount, 0, 0, row.callerFirst);
            }
            const UINT explicitPixel = readPixel();
            resetInputs();
            command_list_globals.at(L"$x").fval = static_cast<float>(x);
            DrawCallInfo call;
            call.InstanceCount = instanceCount;
            call.FirstInstance = row.callerFirst;
            RunCommandList(device.device, device.wrapper.get(), &override.command_list, &call, false);
            RunCommandList(device.device, device.wrapper.get(), &override.post_command_list, &call, true);
            const UINT autoPixel = readPixel();
            const UINT expectedPixel = zeroInstances && x >= 5 ? 0 : expected[x];
            if (autoPixel != explicitPixel || explicitPixel != expectedPixel)
                std::fprintf(stderr, "auto geometry: x=%u instances=%u first=%u explicit=%08x auto=%08x expected=%08x\n",
                    x, instanceCount, row.callerFirst, explicitPixel, autoPixel, expectedPixel);
            require_batch(explicitPixel == expectedPixel && autoPixel == explicitPixel, "auto geometry: native and configured WARP pixels");
        }
    }
    config.load("", 0, true);
    std::filesystem::remove_all(dir);
}

void test_auto_geometry_windows() { test_graphics_window_cases(false); }
void test_optional_game_index() { test_graphics_window_cases(true); }

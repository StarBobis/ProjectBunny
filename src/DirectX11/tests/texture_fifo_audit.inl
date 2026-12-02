void test_fifo_texture_pool()
{
    using namespace migoto::tests;
    IniParameterStateScope saved;
    AuditConfigScope config;
    BatchDevice device;
    IniParameterDeviceResources resources(device);
    const auto folder = config.config.parent_path() / ("fifo-textures-" + std::to_string(GetCurrentProcessId()));
    require_batch(std::filesystem::create_directory(folder), "create private FIFO DDS directory");
    const auto write = [&](const wchar_t *file, UINT color) {
        require_batch(SUCCEEDED(DirectX::SaveDDSTextureToFile(device.context.Get(), texture(device, color).Get(),
            (folder / file).c_str())), "write FIFO DDS");
    };
    write(L"blue.dds", fifoBlue);
    write(L"red.dds", fifoRed);
    write(L"green.dds", fifoGreen);
    const auto prefix = folder.filename().string() + "/";
    auto ini = FifoTextureIni(prefix) + "[Present]\nrun=CommandListProbe\n";
    unsigned slot = 0;
    for (const auto &sample : fifoTextureSamples)
        ini += "post ps-t" + std::to_string(slot++) + "=ref " + sample.resource + "\n";
    cycle_audit_load(config, device, ini.c_str());
    RunCommandList(device.device, device.wrapper.get(), &G->present_command_list, nullptr, false);
    RunCommandList(device.device, device.wrapper.get(), &G->post_present_command_list, nullptr, true);
    slot = 0;
    for (const auto &sample : fifoTextureSamples) {
        const auto captured = bound_resource(device, L'p', slot++);
        if (sample.pixel) {
            require_batch(captured != nullptr, sample.resource);
            require_pixels(device, captured.Get(), sample.pixel);
        } else
            require_batch(!captured, sample.resource);
    }
    const auto retained = bound_resource(device, L'p', 1);
    ini = "[PoolPaint]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix +
        "green.dds\n[Present]\npost ps-t0=ref PoolPaint[0]\n";
    cycle_audit_load(config, device, ini.c_str());
    RunCommandList(device.device, device.wrapper.get(), &G->post_present_command_list, nullptr, true);
    require_pixels(device, bound_resource(device, L'p', 0).Get(), fifoGreen);
    require_pixels(device, retained.Get(), fifoRed);
    config.load("", 0, true);
    for (const auto *file : {L"blue.dds", L"red.dds", L"green.dds"})
        std::filesystem::remove(folder / file);
    std::filesystem::remove(folder);
}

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
    ini = TexturePoolRangeIni(prefix + "green.dds", prefix + "red.dds") + "[Present]\nrun=CommandListRanges\n";
    slot = 0;
    for (const auto &sample : poolRangeSamples)
        ini += "post ps-t" + std::to_string(slot++) + "=ref " + sample.resource + "\n";
    cycle_audit_load(config, device, ini.c_str());
    RunCommandList(device.device, device.wrapper.get(), &G->present_command_list, nullptr, false);
    RunCommandList(device.device, device.wrapper.get(), &G->post_present_command_list, nullptr, true);
    slot = 0;
    for (const auto &sample : poolRangeSamples) {
        const auto captured = bound_resource(device, L'p', slot++);
        require_batch(bool(captured) == bool(sample.pixel), sample.resource);
        if (captured)
            require_pixels(device, captured.Get(), sample.pixel);
    }
    {
        CycleAuditIncludeFile scoped(config.config.parent_path(), poolSizeNamespace);
        for (unsigned size : {3u, 9u}) {
            cycle_audit_load(config, device, PoolCapacityIni(size).c_str(), "include=f193-namespace.ini\n");
            require_batch(cycle_audit_value(L"$capacity") == size && cycle_audit_value(L"$fixed") == 5 &&
                cycle_audit_value(L"$fifo") == 4 && cycle_audit_value(L"$guard") == 37,
                "Constants reads empty pools and ignores assignments referencing missing or zero-sized pools");
            RunCommandList(device.device, device.wrapper.get(), &G->present_command_list, nullptr, false);
            RunCommandList(device.device, device.wrapper.get(), &G->post_present_command_list, nullptr, true);
            require_batch(cycle_audit_value(L"$scoped") == 7 && cycle_audit_value(L"$fallback") == 5 &&
                cycle_audit_value(L"$qualified") == 9, "pool sizes resolve local, global and qualified names");
            KeyOverride key(KeyOverrideType::HOLD);
            key.ParseIniSection(L"KeyCapacity");
            key.DownEvent(device.device);
            cycle_audit_flush(device);
            require_batch(cycle_audit_value(L"$fromkey") == 4, "invalid pool Key condition leaves the command active");
            key.UpEvent(device.device);
            cycle_audit_flush(device);
        }
    }
    config.load("", 0, true);
    for (const auto *file : {L"blue.dds", L"red.dds", L"green.dds"})
        std::filesystem::remove(folder / file);
    std::filesystem::remove(folder);
}

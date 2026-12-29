#include "CommandList.h"
#include "DLLMainHook.h"
#include "Globals.h"
#include "HackerContext.h"
#include "HackerDevice.h"
#include "HackerDXGI.h"
#include "IniHandler.h"
#include "SSMTBridge.h"
#include "SSMTOverlayText.h"
#include "../common/DxbcContainerValidation.h"
#include "../common/SSMTPersistentSettings.h"

#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

namespace fs = std::filesystem;

void check(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL DX11 SSMT integration regression: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

std::string read_bytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    check(in.good(), "read bytes from file");
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_bytes(const fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    check(out.good(), "write bytes to file");
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    check(out.good(), "flush bytes to file");
}

struct ScopedModuleHandle {
    HMODULE mod = nullptr;
    explicit ScopedModuleHandle(HMODULE h) : mod(h) {}
    ScopedModuleHandle(const ScopedModuleHandle&) = delete;
    ScopedModuleHandle& operator=(const ScopedModuleHandle&) = delete;
    ~ScopedModuleHandle()
    {
        if (mod) {
            FreeLibrary(mod);
        }
    }
    HMODULE get() const { return mod; }
};

struct ScopedTestDir {
    fs::path dir;
    ScopedTestDir()
    {
        wchar_t temp[MAX_PATH] = {};
        check(GetTempPathW(MAX_PATH, temp) != 0, "GetTempPathW");
        dir = fs::path(temp) / (L"projectbunny_ssmt_test_" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        check(fs::create_directories(dir, ec) && !ec, "create temp test dir");
    }
    ~ScopedTestDir()
    {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

struct LockWorkerState {
    std::wstring path;
    SSMTSettings::Result saveResult;
    SSMTSettings::Result resetResult;
};

DWORD WINAPI lock_contention_worker(LPVOID param)
{
    auto* state = static_cast<LockWorkerState*>(param);
    state->saveResult = SSMTSettings::Save(state->path, {{L"$\\mods\\blocked\\k", 1.0f}});
    state->resetResult = SSMTSettings::Reset(state->path);
    return 0;
}

void test_ssmt_settings_inplace_merge_backup_and_lock(const fs::path& root)
{
    const fs::path userIni = root / L"d3dx_user.ini";
    const std::string initial =
        "\xef\xbb\xbf; user header comment\r\n"
        "[CustomSection]\r\n"
        "keep_me = 42\r\n"
        "\r\n"
        "[Constants]\r\n"
        "; active variable comment\r\n"
        "$\\mods\\[a];#test\\mod.ini\\flag = 1 ; inline note\r\n"
        "$\\mods\\stale\\mod.ini\\old = 7\r\n"
        "$\\mods\\unknown\\mod.ini\\keep = 9\r\n";
    write_bytes(userIni, initial);

    // 1. In-place merge updates matching key (including [] ; # markers),
    //    preserves BOM, CRLF, comments, non-[Constants] section, unknown keys,
    //    and removes explicitly excluded keys while creating .ssmt-backup-*.
    const std::unordered_set<std::wstring> excluded = {L"$\\mods\\stale\\mod.ini\\old"};
    const SSMTSettings::Values active = {
        {L"$\\mods\\[a];#test\\mod.ini\\flag", 3.0f},
        {L"$\\mods\\new\\mod.ini\\added", 2.5f},
    };
    const auto saved = SSMTSettings::Save(userIni.wstring(), active, &excluded);
    check(saved.success && saved.changed, "Save succeeds and reports changed");
    check(!saved.backup_path.empty() && fs::exists(saved.backup_path), "backup file created");
    check(read_bytes(saved.backup_path) == initial, "backup matches original bytes verbatim");

    const std::string merged = read_bytes(userIni);
    check(merged.compare(0, 3, "\xef\xbb\xbf") == 0, "UTF-8 BOM preserved");
    check(merged.find("[CustomSection]\r\nkeep_me = 42\r\n") != std::string::npos, "non-[Constants] section preserved");
    check(merged.find("$\\mods\\[a];#test\\mod.ini\\flag = 3 ; inline note\r\n") != std::string::npos,
        "marker-char key updated in-place with inline comment");
    check(merged.find("$\\mods\\stale\\mod.ini\\old") == std::string::npos, "excluded key removed");
    check(merged.find("$\\mods\\unknown\\mod.ini\\keep = 9\r\n") != std::string::npos, "unknown key preserved");
    check(merged.find("$\\mods\\new\\mod.ini\\added = 2.5\r\n") != std::string::npos, "new key appended to [Constants]");

    // 2. Identical save is a clean no-op without creating a redundant backup.
    const auto noop = SSMTSettings::Save(userIni.wstring(), active, &excluded);
    check(noop.success && !noop.changed && noop.backup_path.empty(), "identical save reports changed=false without backup");

    // 3. Cross-process named mutex contention returns ERROR_BUSY without modifying file.
    const std::wstring lockName = SSMTSettings::BuildLockNameForTesting(userIni.wstring());
    check(lockName.rfind(L"Local\\SSMT.UserSettings.v1.", 0) == 0, "lock name prefix matches SSMT4 contract");

    HANDLE held = CreateMutexW(nullptr, TRUE, lockName.c_str());
    check(held != nullptr, "acquire test mutex");
    LockWorkerState state{userIni.wstring(), {}, {}};
    HANDLE thread = CreateThread(nullptr, 0, &lock_contention_worker, &state, 0, nullptr);
    check(thread != nullptr, "spawn mutex contention worker thread");
    check(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0, "worker thread finishes");
    CloseHandle(thread);
    ReleaseMutex(held);
    CloseHandle(held);

    check(!state.saveResult.success && state.saveResult.error == ERROR_BUSY, "Save returns ERROR_BUSY when locked");
    check(!state.resetResult.success && state.resetResult.error == ERROR_BUSY, "Reset returns ERROR_BUSY when locked");
    check(read_bytes(userIni) == merged, "locked Save/Reset leave file untouched");

    // 4. Directory target is rejected with ERROR_ACCESS_DENIED.
    const auto dirReject = SSMTSettings::Save(root.wstring(), {{L"$x", 1.0f}});
    check(!dirReject.success && dirReject.error == ERROR_ACCESS_DENIED, "directory target rejected");

    // 5. Reset backs up and deletes target; second Reset on missing file succeeds with changed=false.
    const auto reset1 = SSMTSettings::Reset(userIni.wstring());
    check(reset1.success && reset1.changed, "Reset removes existing file");
    check(!fs::exists(userIni), "file deleted after Reset");
    check(!reset1.backup_path.empty() && read_bytes(reset1.backup_path) == merged, "Reset preserves backup");

    const auto reset2 = SSMTSettings::Reset(userIni.wstring());
    check(reset2.success && !reset2.changed, "Reset on missing file succeeds with changed=false");
}

struct ScopedJunctionConfigFixture {
    HINSTANCE prevModule = migoto_handle;
    std::wstring prevUserConfig = G->user_config;
    int prevDirty = G->user_config_dirty;
    bool prevConfigInit = G->gConfigInitialized;
    bool prevShowWarnings = G->gShowWarnings;
    fs::path exeDir;
    fs::path mainIni;
    fs::path userIni;
    fs::path hiddenRoot;
    fs::path junctionSlot;
    fs::path vaultTarget;

    explicit ScopedJunctionConfigFixture(const fs::path& tempRoot)
    {
        wchar_t executable[MAX_PATH] = {};
        check(GetModuleFileNameW(nullptr, executable, MAX_PATH) != 0, "locate test executable");
        exeDir = fs::path(executable).parent_path();
        const std::wstring suffix = std::to_wstring(GetCurrentProcessId());
        mainIni = exeDir / L"d3dx.ini";
        userIni = exeDir / (L"ssmt_junction_user_" + suffix + L".ini");
        hiddenRoot = exeDir / (L"ssmt_immutable_" + suffix);
        junctionSlot = hiddenRoot / L"slot_01";
        vaultTarget = tempRoot / L"vault_revision";

        std::error_code ec;
        check(!fs::exists(mainIni), "refuse to overwrite existing d3dx.ini");
        check(fs::create_directories(hiddenRoot, ec) && !ec, "create hiddenRoot");
        check(fs::create_directories(vaultTarget, ec) && !ec, "create vaultTarget");
        check(SetFileAttributesW(hiddenRoot.c_str(), FILE_ATTRIBUTE_HIDDEN) != 0, "mark hiddenRoot hidden");
    }

    ~ScopedJunctionConfigFixture()
    {
        G->constants_command_list.clear();
        G->post_constants_command_list.clear();
        persistent_variables.clear();
        command_list_globals.clear();
        migoto_handle = prevModule;
        G->user_config = prevUserConfig;
        G->user_config_dirty = prevDirty;
        G->gConfigInitialized = prevConfigInit;
        G->gShowWarnings = prevShowWarnings;

        RemoveDirectoryW(junctionSlot.c_str());
        SetFileAttributesW(hiddenRoot.c_str(), FILE_ATTRIBUTE_NORMAL);
        std::error_code ec;
        fs::remove_all(hiddenRoot, ec);
        DeleteFileW(mainIni.c_str());
        DeleteFileW(userIni.c_str());
        const std::wstring prefix = userIni.filename().wstring() + L".ssmt-";
        for (const auto& entry : fs::directory_iterator(exeDir, ec)) {
            if (entry.path().filename().wstring().rfind(prefix, 0) == 0)
                DeleteFileW(entry.path().c_str());
        }
    }
};

void test_hidden_immutable_root_and_junction(const fs::path& root)
{
    ScopedJunctionConfigFixture fixture(root / L"junction");

    write_bytes(
        fixture.vaultTarget / L"mod.ini",
        "[Constants]\n"
        "global persist $junction_flag = 1\n");

    // Create an NTFS directory junction without requiring admin privileges.
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + fixture.junctionSlot.wstring() + L"\" \"" +
        fixture.vaultTarget.wstring() + L"\" >nul 2>&1";
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    check(CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0,
        "spawn mklink /J");
    check(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0, "wait mklink /J");
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    check(exitCode == 0 && fs::exists(fixture.junctionSlot / L"mod.ini"), "NTFS directory junction created");

    const std::string hiddenName = fixture.hiddenRoot.filename().string();
    const std::string userIniName = fixture.userIni.filename().string();
    write_bytes(
        fixture.mainIni,
        "[Logging]\n"
        "log_level = disabled\n"
        "show_warnings = 0\n"
        "[System]\n"
        "skip_early_includes_load = 0\n"
        "[Include]\n"
        "include_recursive = " + hiddenName + "\n"
        "user_config = " + userIniName + "\n");

    migoto_handle = nullptr;
    G->gConfigInitialized = false;
    G->gShowWarnings = false;
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, fixture.mainIni.c_str());
    LoadConfigFile();

    const std::wstring iniNs = fixture.hiddenRoot.filename().wstring() + L"\\slot_01\\mod.ini";
    const std::wstring expectedKey = get_namespaced_var_name_lower(L"$junction_flag", &iniNs);
    auto found = command_list_globals.find(expectedKey);
    check(found != command_list_globals.end(), "loaded persist var from hidden root + junction slot");
    found->second.fval = 5.0f;
    G->user_config_dirty = 1;
    check(SavePersistentSettings(true), "SavePersistentSettings persists junction var");
    const std::string savedText = read_bytes(fixture.userIni);
    const std::string expectedLine = std::string(expectedKey.begin(), expectedKey.end()) + " = 5";
    check(savedText.find(expectedLine) != std::string::npos,
        "saved user_config contains junction variable");
}

void test_ssmt_bridge_safe_without_host()
{
    SSMTBridge::NotifyD3D11Ready(nullptr, nullptr, nullptr);
    SSMTBridge::NotifyPresent(nullptr, nullptr, nullptr, 0, 0);
}

void test_dx11_extended_interop_and_swapchain_getdevice()
{
    using Microsoft::WRL::ComPtr;

    wchar_t sysDir[MAX_PATH] = {};
    check(GetSystemDirectoryW(sysDir, MAX_PATH) != 0, "GetSystemDirectoryW");
    ScopedModuleHandle d3d11Mod(LoadLibraryW((fs::path(sysDir) / L"d3d11.dll").c_str()));
    check(d3d11Mod.get() != nullptr, "load system d3d11.dll");
    auto createDevice = reinterpret_cast<decltype(&D3D11CreateDevice)>(GetProcAddress(d3d11Mod.get(), "D3D11CreateDevice"));
    check(createDevice != nullptr, "resolve D3D11CreateDevice");

    ComPtr<ID3D11Device> baseDev;
    ComPtr<ID3D11DeviceContext> baseCtx;
    check(SUCCEEDED(createDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &baseDev, nullptr, &baseCtx)), "create WARP D3D11 device");
    ComPtr<ID3D11Device1> nativeDev1;
    ComPtr<ID3D11DeviceContext1> nativeCtx1;
    check(SUCCEEDED(baseDev.As(&nativeDev1)) && SUCCEEDED(baseCtx.As(&nativeCtx1)), "QI native Device1/Context1");

    const bool prevPlatformUpdate = G->enable_platform_update;
    G->enable_platform_update = true;

    nativeDev1->AddRef();
    nativeCtx1->AddRef();
    ComPtr<ID3D11Device5> wrappedDev;
    wrappedDev.Attach(new HackerDevice(nativeDev1.Get(), nativeCtx1.Get()));
    auto* rawHackerDev = static_cast<HackerDevice*>(wrappedDev.Get());
    ComPtr<ID3D11DeviceContext4> wrappedCtx;
    wrappedCtx.Attach(new HackerContext(nativeDev1.Get(), nativeCtx1.Get()));
    auto* rawHackerCtx = static_cast<HackerContext*>(wrappedCtx.Get());
    rawHackerCtx->SetHackerDevice(rawHackerDev);
    rawHackerDev->SetHackerContext(rawHackerCtx);

    // 1. Device2..5 & Context2..4 QI preserve wrapper identity
    ComPtr<ID3D11Device3> dev3;
    ComPtr<ID3D11Device5> dev5;
    check(SUCCEEDED(wrappedDev.As(&dev3)) && SUCCEEDED(wrappedDev.As(&dev5)), "QI ID3D11Device3/5 on HackerDevice");
    check(static_cast<void*>(dev3.Get()) == static_cast<void*>(rawHackerDev), "ID3D11Device3 returns wrapped HackerDevice");
    check(static_cast<void*>(dev5.Get()) == static_cast<void*>(rawHackerDev), "ID3D11Device5 returns wrapped HackerDevice");

    ComPtr<ID3D11DeviceContext3> ctx3;
    ComPtr<ID3D11DeviceContext4> ctx4;
    check(SUCCEEDED(wrappedCtx.As(&ctx3)) && SUCCEEDED(wrappedCtx.As(&ctx4)), "QI ID3D11DeviceContext3/4 on HackerContext");
    check(static_cast<void*>(ctx3.Get()) == static_cast<void*>(rawHackerCtx), "ID3D11DeviceContext3 returns wrapped HackerContext");

    // 2. GetImmediateContext2/3 & CreateDeferredContext2/3 return wrapped HackerContext
    ComPtr<ID3D11DeviceContext2> imm2;
    ComPtr<IUnknown> passThroughDev;
    ComPtr<IUnknown> passThroughCtx;
    check(SUCCEEDED(wrappedDev->QueryInterface(IID_GimiPassThroughDevice, &passThroughDev)) && passThroughDev.Get() == nativeDev1.Get(),
        "IID_GimiPassThroughDevice returns native ID3D11Device1");
    check(SUCCEEDED(wrappedCtx->QueryInterface(IID_GimiPassThroughContext, &passThroughCtx)) && passThroughCtx.Get() == nativeCtx1.Get(),
        "IID_GimiPassThroughContext returns native ID3D11DeviceContext1");
    passThroughCtx.Reset();
    passThroughDev.Reset();

    ComPtr<ID3D11DeviceContext3> imm3;
    dev3->GetImmediateContext2(&imm2);
    dev3->GetImmediateContext3(&imm3);
    check(imm2.Get() == rawHackerCtx && imm3.Get() == rawHackerCtx, "GetImmediateContext2/3 return wrapped HackerContext");

    ComPtr<ID3D11DeviceContext2> def2;
    ComPtr<ID3D11DeviceContext3> def3;
    check(SUCCEEDED(dev3->CreateDeferredContext2(0, &def2)) && SUCCEEDED(dev3->CreateDeferredContext3(0, &def3)),
        "CreateDeferredContext2/3 succeed");
    void* hackerProbe2 = nullptr;
    void* hackerProbe3 = nullptr;
    check(SUCCEEDED(def2->QueryInterface(IID_HackerContext, &hackerProbe2)) && hackerProbe2 != nullptr,
        "CreateDeferredContext2 returns wrapped HackerContext");
    static_cast<IUnknown*>(hackerProbe2)->Release();
    check(SUCCEEDED(def3->QueryInterface(IID_HackerContext, &hackerProbe3)) && hackerProbe3 != nullptr,
        "CreateDeferredContext3 returns wrapped HackerContext");
    static_cast<IUnknown*>(hackerProbe3)->Release();

    // 3. CreateTexture2D1 & CreateTexture3D1 route through HackerDevice resource hash tracking
    D3D11_TEXTURE2D_DESC1 t2d = {};
    t2d.Width = 16;
    t2d.Height = 16;
    t2d.MipLevels = 1;
    t2d.ArraySize = 1;
    t2d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    t2d.SampleDesc.Count = 1;
    t2d.Usage = D3D11_USAGE_DEFAULT;
    t2d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D1> tex2d1;
    check(SUCCEEDED(dev3->CreateTexture2D1(&t2d, nullptr, &tex2d1)) && tex2d1, "CreateTexture2D1 succeeds");
    {
        EnterCriticalSectionPretty(&G->mResourcesLock);
        const bool tracked = G->mResources.count(tex2d1.Get()) != 0;
        LeaveCriticalSection(&G->mResourcesLock);
        check(tracked, "CreateTexture2D1 registers resource hash tracking");
    }

    D3D11_TEXTURE3D_DESC1 t3d = {};
    t3d.Width = 4;
    t3d.Height = 4;
    t3d.Depth = 4;
    t3d.MipLevels = 1;
    t3d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    t3d.Usage = D3D11_USAGE_DEFAULT;
    t3d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture3D1> tex3d1;
    check(SUCCEEDED(dev3->CreateTexture3D1(&t3d, nullptr, &tex3d1)) && tex3d1, "CreateTexture3D1 succeeds");
    {
        EnterCriticalSectionPretty(&G->mResourcesLock);
        const bool tracked = G->mResources.count(tex3d1.Get()) != 0;
        LeaveCriticalSection(&G->mResourcesLock);
        check(tracked, "CreateTexture3D1 registers resource hash tracking");
    }

    // 4. CreateUnorderedAccessView1 applies override_num_elements offset expansion
    D3D11_BUFFER_DESC bufDesc = {};
    bufDesc.ByteWidth = 64 * 4; // 64 uints
    bufDesc.Usage = D3D11_USAGE_DEFAULT;
    bufDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Buffer> uavBuf;
    check(SUCCEEDED(dev3->CreateBuffer(&bufDesc, nullptr, &uavBuf)) && uavBuf, "CreateBuffer for UAV1");
    uint32_t bufHash = 0;
    {
        EnterCriticalSectionPretty(&G->mResourcesLock);
        bufHash = G->mResources.at(uavBuf.Get()).hash;
        LeaveCriticalSection(&G->mResourcesLock);
    }
    TextureOverride uavOverride;
    uavOverride.override_num_elements = 64;
    {
        CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
        G->mTextureOverrideMap[bufHash].push_back(uavOverride);
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 uavDesc = {};
    uavDesc.Format = DXGI_FORMAT_R32_UINT;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 16;
    uavDesc.Buffer.NumElements = 8;
    ComPtr<ID3D11UnorderedAccessView1> uav1;
    check(SUCCEEDED(dev3->CreateUnorderedAccessView1(uavBuf.Get(), &uavDesc, &uav1)) && uav1, "CreateUnorderedAccessView1 succeeds");
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 actualUav = {};
    uav1->GetDesc1(&actualUav);
    check(actualUav.Buffer.FirstElement == 16 && actualUav.Buffer.NumElements == 48,
        "CreateUnorderedAccessView1 expands NumElements to total_elements - FirstElement");
    {
        CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
        G->mTextureOverrideMap.erase(bufHash);
    }

    // 5. HackerSwapChain::GetDevice returns wrapped HackerDevice (not unwrapped native device)
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    check(SUCCEEDED(nativeDev1.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
        SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))), "get DXGI factory2");
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"SSMTInteropTest", WS_OVERLAPPEDWINDOW,
        0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(hwnd != nullptr, "create test HWND");
    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    scDesc.Width = 64;
    scDesc.Height = 64;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> nativeSc;
    check(SUCCEEDED(factory->CreateSwapChainForHwnd(nativeDev1.Get(), hwnd, &scDesc, nullptr, nullptr, &nativeSc)),
        "create WARP swap chain");
    ComPtr<IDXGISwapChain1> wrappedSc;
    wrappedSc.Attach(new HackerSwapChain(nativeSc.Detach(), rawHackerDev, rawHackerCtx));
    ComPtr<ID3D11Device> scDevice;
    check(SUCCEEDED(wrappedSc->GetDevice(IID_PPV_ARGS(&scDevice))) && scDevice.Get() == rawHackerDev,
        "HackerSwapChain::GetDevice returns wrapped HackerDevice");

    // 6. Platform update disabled rejects Device2..5 / Context2..4 cleanly
    G->enable_platform_update = false;
    ComPtr<ID3D11Device3> blockedDev3;
    ComPtr<ID3D11DeviceContext3> blockedCtx3;
    check(wrappedDev.As(&blockedDev3) == E_NOINTERFACE && wrappedCtx.As(&blockedCtx3) == E_NOINTERFACE,
        "enable_platform_update=false rejects extended D3D11 interfaces");
    G->enable_platform_update = prevPlatformUpdate;

    scDevice.Reset();
    wrappedSc.Reset();
    DestroyWindow(hwnd);
    uav1.Reset();
    uavBuf.Reset();
    tex3d1.Reset();
    tex2d1.Reset();
    def3.Reset();
    def2.Reset();
    imm3.Reset();
    imm2.Reset();
    ctx4.Reset();
    ctx3.Reset();
    dev5.Reset();
    dev3.Reset();
    wrappedCtx.Reset();
    wrappedDev.Reset();
    factory.Reset();
    adapter.Reset();
    dxgiDev.Reset();
    nativeCtx1.Reset();
    nativeDev1.Reset();
    baseCtx.Reset();
    baseDev.Reset();
}

void test_dx11_multi_device_iniparams_and_frame_commands()
{
    using Microsoft::WRL::ComPtr;
    wchar_t sysDir[MAX_PATH] = {};
    check(GetSystemDirectoryW(sysDir, MAX_PATH) != 0, "GetSystemDirectoryW for multi-device test");
    ScopedModuleHandle d3d11Mod(LoadLibraryW((fs::path(sysDir) / L"d3d11.dll").c_str()));
    check(d3d11Mod.get() != nullptr, "load system d3d11.dll for multi-device test");
    auto createDevice = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
        GetProcAddress(d3d11Mod.get(), "D3D11CreateDevice"));
    check(createDevice != nullptr, "resolve D3D11CreateDevice for multi-device test");

    auto makeWarpPair = [&](ComPtr<ID3D11Device1>& outNativeDev, ComPtr<ID3D11DeviceContext1>& outNativeCtx,
                            ComPtr<ID3D11Device>& outWrappedDev, ComPtr<ID3D11DeviceContext>& outWrappedCtx,
                            HackerDevice*& outHackerDev, HackerContext*& outHackerCtx) {
        ComPtr<ID3D11Device> rawDev;
        ComPtr<ID3D11DeviceContext> rawCtx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &rawDev, &fl, &rawCtx);
        check(SUCCEEDED(hr) && rawDev && rawCtx, "create WARP device for multi-device test");
        check(SUCCEEDED(rawDev.As(&outNativeDev)) && SUCCEEDED(rawCtx.As(&outNativeCtx)),
            "query ID3D11Device1/Context1 for multi-device test");
        outNativeDev->AddRef();
        outNativeCtx->AddRef();
        outHackerDev = new HackerDevice(outNativeDev.Get(), outNativeCtx.Get());
        outHackerCtx = new HackerContext(outNativeDev.Get(), outNativeCtx.Get());
        outHackerDev->SetHackerContext(outHackerCtx);
        outHackerCtx->SetHackerDevice(outHackerDev);
        outWrappedDev.Attach(outHackerDev);
        outWrappedCtx.Attach(outHackerCtx);
    };

    ComPtr<ID3D11Device1> nativeDevA, nativeDevB;
    ComPtr<ID3D11DeviceContext1> nativeCtxA, nativeCtxB;
    ComPtr<ID3D11Device> wrappedDevA, wrappedDevB;
    ComPtr<ID3D11DeviceContext> wrappedCtxA, wrappedCtxB;
    HackerDevice *devA = nullptr, *devB = nullptr;
    HackerContext *ctxA = nullptr, *ctxB = nullptr;
    makeWarpPair(nativeDevA, nativeCtxA, wrappedDevA, wrappedCtxA, devA, ctxA);
    makeWarpPair(nativeDevB, nativeCtxB, wrappedDevB, wrappedCtxB, devB, ctxB);

    const auto prevIniParams = G->iniParams;
    const int prevReserved = G->iniParamsReserved;
    const int prevReg = G->IniParamsReg;
    const uint64_t prevGen = G->iniParamsGeneration.load(std::memory_order_acquire);

    G->IniParamsReg = 120;
    G->iniParamsReserved = 4;
    G->iniParams.assign(4, DirectX::XMFLOAT4(1.0f, 2.0f, 3.0f, 4.0f));
    const uint64_t targetGen = G->iniParamsGeneration.fetch_add(1, std::memory_order_release) + 1;

    // Simulate reload completing on device A only
    devA->CreateIniParamResources();
    ctxA->Bind3DMigotoResources();
    check(devA->mIniParamsGeneration == targetGen && devA->mIniResourceView != nullptr,
        "device A synchronized IniParams generation");
    check(devB->mIniParamsGeneration != targetGen && devB->mIniResourceView == nullptr,
        "device B initially has stale IniParams generation");

    // Lazy sync on device B context
    ctxB->EnsureIniParams();
    check(devB->mIniParamsGeneration == targetGen && devB->mIniResourceView != nullptr,
        "EnsureIniParams lazily creates IniParams resources on secondary device");
    ComPtr<ID3D11ShaderResourceView> boundSrv;
    nativeCtxB->PSGetShaderResources(G->IniParamsReg, 1, &boundSrv);
    check(boundSrv.Get() == devB->mIniResourceView,
        "EnsureIniParams binds secondary device IniParams SRV to pipeline");

    // Clearing IniParams on reload must unbind the previously bound slot, and must not clobber
    // unrelated slots when no IniParams SRV was ever bound there.
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 4;
    td.Height = 4;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> gameTex;
    ComPtr<ID3D11ShaderResourceView> gameSrv;
    check(SUCCEEDED(nativeDevB->CreateTexture2D(&td, nullptr, &gameTex)) &&
        SUCCEEDED(nativeDevB->CreateShaderResourceView(gameTex.Get(), nullptr, &gameSrv)),
        "create unrelated game SRV for IniParams unbind regression");
    nativeCtxB->PSSetShaderResources(0, 1, gameSrv.GetAddressOf());
    G->iniParamsReserved = 0;
    G->iniParams.clear();
    G->iniParamsGeneration.fetch_add(1, std::memory_order_release);
    ctxB->EnsureIniParams();
    boundSrv.Reset();
    nativeCtxB->PSGetShaderResources(120, 1, &boundSrv);
    check(boundSrv == nullptr, "clearing IniParams unbinds previously bound IniParamsReg slot");
    G->IniParamsReg = 0;
    G->iniParamsGeneration.fetch_add(1, std::memory_order_release);
    ctxB->EnsureIniParams();
    ComPtr<ID3D11ShaderResourceView> slot0Srv;
    nativeCtxB->PSGetShaderResources(0, 1, &slot0Srv);
    check(slot0Srv.Get() == gameSrv.Get(),
        "empty IniParams does not clobber an unrelated game SRV slot");
    slot0Srv.Reset();
    gameSrv.Reset();
    gameTex.Reset();

    // Frame command tracking for multi-swapchain ownership
    ctxB->ResetCallCounters();
    check(!ctxB->HasFrameCommands(), "HasFrameCommands starts false after reset");
    ctxB->Draw(3, 0);
    check(ctxB->HasFrameCommands(), "HasFrameCommands becomes true after Draw");
    ctxB->ResetCallCounters();
    check(!ctxB->HasFrameCommands(), "HasFrameCommands resets to false");

    // Restore globals cleanly
    G->iniParams = prevIniParams;
    G->iniParamsReserved = prevReserved;
    G->IniParamsReg = prevReg;
    G->iniParamsGeneration.store(prevGen, std::memory_order_release);

    boundSrv.Reset();
    wrappedCtxB.Reset();
    wrappedDevB.Reset();
    wrappedCtxA.Reset();
    wrappedDevA.Reset();
    nativeCtxB.Reset();
    nativeDevB.Reset();
    nativeCtxA.Reset();
    nativeDevA.Reset();
}

void test_ssmt_settings_legacy_encodings_hardlink_and_equals_key(const fs::path& root)
{
    // 1. Legacy non-UTF8 (CP936/GBK bytes) d3dx_user.ini must not abort F10 save.
    const fs::path gbkIni = root / L"d3dx_user_gbk.ini";
    const std::string gbkInitial =
        "; legacy header\r\n"
        "[Constants]\r\n"
        "$\\mods\\\xb2\xe2\xca\xd4\\mod.ini\\flag = 1\r\n"
        "$legacy_keep = 42\r\n";
    write_bytes(gbkIni, gbkInitial);

    const auto gbkSaved = SSMTSettings::Save(gbkIni.wstring(), {{L"$legacy_keep", 99.0f}});
    check(gbkSaved.success && gbkSaved.changed, "Save upgrades legacy non-UTF8 d3dx_user.ini instead of failing");
    check(!gbkSaved.backup_path.empty() && read_bytes(gbkSaved.backup_path) == gbkInitial,
        "legacy non-UTF8 backup preserves original raw bytes verbatim");
    const std::string gbkMerged = read_bytes(gbkIni);
    check(gbkMerged.find("$legacy_keep = 99\r\n") != std::string::npos,
        "legacy non-UTF8 save updates active variable");
    check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        gbkMerged.data(), static_cast<int>(gbkMerged.size()), nullptr, 0) > 0,
        "upgraded legacy d3dx_user.ini is valid UTF-8");

    // 2. UTF-16LE BOM d3dx_user.ini must also succeed and back up verbatim.
    const fs::path utf16Ini = root / L"d3dx_user_utf16.ini";
    const std::wstring utf16Text = L"[Constants]\r\n$utf16_flag = 1\r\n$utf16_keep = 7\r\n";
    std::string utf16Bytes;
    utf16Bytes.push_back(static_cast<char>(0xFF));
    utf16Bytes.push_back(static_cast<char>(0xFE));
    for (wchar_t ch : utf16Text) {
        utf16Bytes.push_back(static_cast<char>(ch & 0xFF));
        utf16Bytes.push_back(static_cast<char>((ch >> 8) & 0xFF));
    }
    write_bytes(utf16Ini, utf16Bytes);
    const auto utf16Saved = SSMTSettings::Save(utf16Ini.wstring(), {{L"$utf16_flag", 3.0f}});
    check(utf16Saved.success && utf16Saved.changed, "Save upgrades UTF-16LE d3dx_user.ini");
    check(read_bytes(utf16Saved.backup_path) == utf16Bytes, "UTF-16LE backup preserves verbatim bytes");
    const std::string utf16Merged = read_bytes(utf16Ini);
    check(utf16Merged.find("$utf16_flag = 3\r\n") != std::string::npos &&
        utf16Merged.find("$utf16_keep = 7\r\n") != std::string::npos,
        "UTF-16LE save preserves unknown keys and updates active key");

    // 3. Mod folder/file namespace containing '=' and inline comment containing '='.
    const fs::path eqIni = root / L"d3dx_user_eq.ini";
    write_bytes(eqIni,
        "[Constants]\n"
        "$\\mods\\v1=fix\\mod.ini\\flag = 1 ; note a=b\n"
        "$plain = 2 ; comment x=y\n");
    const auto eqSaved = SSMTSettings::Save(eqIni.wstring(), {
        {L"$\\mods\\v1=fix\\mod.ini\\flag", 5.0f},
        {L"$plain", 8.0f},
    });
    check(eqSaved.success && eqSaved.changed, "Save handles '=' inside namespaced mod paths");
    const std::string eqMerged = read_bytes(eqIni);
    check(eqMerged.find("$\\mods\\v1=fix\\mod.ini\\flag = 5 ; note a=b\n") != std::string::npos &&
        eqMerged.find("$plain = 8 ; comment x=y\n") != std::string::npos,
        "Save updates '='-containing key in-place without corrupting inline comments");

    // 4. Hardlinked d3dx_user.ini (nNumberOfLinks > 1) must still save cleanly.
    const fs::path hardlinkIni = root / L"d3dx_user_hardlink.ini";
    const fs::path hardlinkAlias = root / L"d3dx_user_hardlink_alias.ini";
    write_bytes(hardlinkIni, "[Constants]\n$hl = 1\n");
    if (CreateHardLinkW(hardlinkAlias.c_str(), hardlinkIni.c_str(), nullptr)) {
        const auto hlSaved = SSMTSettings::Save(hardlinkIni.wstring(), {{L"$hl", 4.0f}});
        check(hlSaved.success && hlSaved.changed, "Save succeeds when target has nNumberOfLinks > 1");
        check(read_bytes(hardlinkIni).find("$hl = 4\n") != std::string::npos,
            "hardlinked save writes updated value");
        DeleteFileW(hardlinkAlias.c_str());
    }
}

void test_dx11_stale_swapchain_does_not_starve_f10_reload(const fs::path& root)
{
    using Microsoft::WRL::ComPtr;
    ScopedJunctionConfigFixture fixture(root / L"stale_swapchain");

    const std::string userIniName = fixture.userIni.filename().string();
    write_bytes(
        fixture.mainIni,
        "[Logging]\n"
        "log_level = disabled\n"
        "show_warnings = 0\n"
        "[System]\n"
        "skip_early_includes_load = 0\n"
        "config_initialization_delay = -1\n"
        "[Include]\n"
        "user_config = " + userIniName + "\n"
        "[Constants]\n"
        "global persist $f10_reload_check = 1\n");
    // Seed a legacy non-UTF8 d3dx_user.ini so ReloadConfig exercises both
    // stale-swapchain takeover and legacy persistence upgrade end-to-end.
    write_bytes(
        fixture.userIni,
        "[Constants]\r\n"
        "$\\mods\\\xb2\xe2\xca\xd4\\old.ini\\x = 1\r\n"
        "$f10_reload_check = 1\r\n");

    migoto_handle = nullptr;
    G->gConfigInitialized = true;
    G->gShowWarnings = false;
    G->gReloadConfigPending = false;
    G->gWipeUserConfig = false;
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, fixture.mainIni.c_str());
    LoadConfigFile();

    wchar_t sysDir[MAX_PATH] = {};
    check(GetSystemDirectoryW(sysDir, MAX_PATH) != 0, "GetSystemDirectoryW for swapchain test");
    ScopedModuleHandle d3d11Mod(LoadLibraryW((fs::path(sysDir) / L"d3d11.dll").c_str()));
    check(d3d11Mod.get() != nullptr, "load system d3d11.dll for swapchain test");
    auto createDevice = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
        GetProcAddress(d3d11Mod.get(), "D3D11CreateDevice"));
    check(createDevice != nullptr, "resolve D3D11CreateDevice for swapchain test");

    struct WarpSwapChainFixture {
        HWND hwnd = nullptr;
        ComPtr<ID3D11Device1> nativeDev;
        ComPtr<ID3D11DeviceContext1> nativeCtx;
        ComPtr<ID3D11Device> wrappedDev;
        ComPtr<ID3D11DeviceContext> wrappedCtx;
        HackerDevice* dev = nullptr;
        HackerContext* ctx = nullptr;
        ComPtr<IDXGISwapChain1> wrappedSc;
        HackerSwapChain* sc = nullptr;

        ~WarpSwapChainFixture()
        {
            wrappedSc.Reset();
            wrappedCtx.Reset();
            wrappedDev.Reset();
            nativeCtx.Reset();
            nativeDev.Reset();
            if (hwnd) DestroyWindow(hwnd);
        }
    };

    auto makeSwapChain = [&](WarpSwapChainFixture& out) {
        ComPtr<ID3D11Device> rawDev;
        ComPtr<ID3D11DeviceContext> rawCtx;
        check(SUCCEEDED(createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &rawDev, nullptr, &rawCtx)), "create WARP device for F10 swapchain test");
        check(SUCCEEDED(rawDev.As(&out.nativeDev)) && SUCCEEDED(rawCtx.As(&out.nativeCtx)),
            "QI Device1/Context1 for F10 swapchain test");
        out.nativeDev->AddRef();
        out.nativeCtx->AddRef();
        out.dev = new HackerDevice(out.nativeDev.Get(), out.nativeCtx.Get());
        out.ctx = new HackerContext(out.nativeDev.Get(), out.nativeCtx.Get());
        out.dev->SetHackerContext(out.ctx);
        out.ctx->SetHackerDevice(out.dev);
        out.wrappedDev.Attach(out.dev);
        out.wrappedCtx.Attach(out.ctx);

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        check(SUCCEEDED(out.nativeDev.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))), "get DXGI factory for F10 swapchain test");
        out.hwnd = CreateWindowExW(0, L"STATIC", L"SSMTF10Test", WS_OVERLAPPEDWINDOW,
            0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        check(out.hwnd != nullptr, "create HWND for F10 swapchain test");
        DXGI_SWAP_CHAIN_DESC1 scDesc = {};
        scDesc.Width = 64;
        scDesc.Height = 64;
        scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> nativeSc;
        check(SUCCEEDED(factory->CreateSwapChainForHwnd(
            out.nativeDev.Get(), out.hwnd, &scDesc, nullptr, nullptr, &nativeSc)),
            "create WARP swapchain for F10 test");
        out.sc = new HackerSwapChain(nativeSc.Detach(), out.dev, out.ctx);
        out.wrappedSc.Attach(out.sc);
        out.sc->RegisterFrameActionOwner(true);
    };

    const unsigned prevFrameNo = G->frame_no;
    const bool prevSuppress = G->suppress_overlay;
    {
        WarpSwapChainFixture first, second;
        makeSwapChain(first);
        makeSwapChain(second);

        // 1. First swap chain draws & presents, becoming rendering_owner.
        first.ctx->Draw(3, 0);
        G->suppress_overlay = true;
        const unsigned frameBeforeFirst = G->frame_no;
        check(SUCCEEDED(first.sc->Present(0, 0)), "first swapchain Present succeeds");
        check(G->frame_no == frameBeforeFirst + 1, "first active swapchain runs global frame actions");

        // 2. While first is actively presenting (<500ms), second does not double-run global actions.
        G->suppress_overlay = true;
        check(SUCCEEDED(second.sc->Present(0, 0)), "second swapchain Present succeeds");
        check(G->frame_no == frameBeforeFirst + 1,
            "second swapchain does not double-run global actions while first is actively presenting");

        // 3. First stays alive (NOT released!) and stops presenting (>500ms).
        //    User modifies a persist var and triggers F10 reload (gReloadConfigPending = true).
        Sleep(600);
        command_list_globals.at(L"$f10_reload_check").fval = 42.0f;
        G->user_config_dirty = 1;
        G->gReloadConfigPending = true;

        second.ctx->Draw(3, 0);
        G->suppress_overlay = true;
        check(SUCCEEDED(second.sc->Present(0, 0)), "second swapchain Present after idle takeover succeeds");
        check(G->frame_no == frameBeforeFirst + 2,
            "second swapchain takes over global frame actions after earlier swapchain goes idle");
        check(!G->gReloadConfigPending,
            "F10 ReloadConfig executes on active swapchain even while idle first swapchain remains alive");
        check(command_list_globals.at(L"$f10_reload_check").fval == 42.0f,
            "F10 ReloadConfig persisted and reloaded value from legacy non-UTF8 d3dx_user.ini");
    }

    // 4. Non-presenting rendering swap chain + presenting proxy swap chain must still run global actions.
    {
        WarpSwapChainFixture renderer, proxy;
        makeSwapChain(renderer);
        makeSwapChain(proxy);

        renderer.ctx->Draw(3, 0);
        G->suppress_overlay = true;
        const unsigned frameBeforeProxy = G->frame_no;
        check(SUCCEEDED(proxy.sc->Present(0, 0)), "proxy swapchain Present succeeds");
        check(G->frame_no == frameBeforeProxy + 1,
            "proxy swapchain drives global frame actions for non-presenting rendering owner");
    }

    G->frame_no = prevFrameNo;
    G->suppress_overlay = prevSuppress;
}

void test_dx11_foreign_bin_cache_discarded_and_hlsl_compiled()
{
    using Microsoft::WRL::ComPtr;

    // 1. Direct unit checks on migoto::IsValidDxbcContainer.
    check(!migoto::IsValidDxbcContainer(nullptr, 0), "null rejected");
    const uint8_t tooShort[16] = {'D', 'X', 'B', 'C'};
    check(!migoto::IsValidDxbcContainer(tooShort, sizeof(tooShort)), "truncated <32B rejected");
    std::vector<uint8_t> minimalDxbc(32, 0);
    minimalDxbc[0] = 'D'; minimalDxbc[1] = 'X'; minimalDxbc[2] = 'B'; minimalDxbc[3] = 'C';
    const uint32_t minimalSize = 32;
    std::memcpy(minimalDxbc.data() + 24, &minimalSize, sizeof(minimalSize));
    check(migoto::IsValidDxbcContainer(minimalDxbc.data(), minimalDxbc.size()), "valid minimal DXBC accepted");
    std::vector<uint8_t> wrongSize = minimalDxbc;
    const uint32_t badSize = 64;
    std::memcpy(wrongSize.data() + 24, &badSize, sizeof(badSize));
    check(!migoto::IsValidDxbcContainer(wrongSize.data(), wrongSize.size()), "mismatched declaredSize rejected");
    std::vector<uint8_t> foreignHeader(24 + minimalDxbc.size(), 0);
    const uint64_t foreignVersion = 1, foreignHash = 0x4acdc1f78be55e14ULL, foreignPayload = minimalDxbc.size();
    std::memcpy(foreignHeader.data() + 0, &foreignVersion, sizeof(foreignVersion));
    std::memcpy(foreignHeader.data() + 8, &foreignHash, sizeof(foreignHash));
    std::memcpy(foreignHeader.data() + 16, &foreignPayload, sizeof(foreignPayload));
    std::memcpy(foreignHeader.data() + 24, minimalDxbc.data(), minimalDxbc.size());
    check(!migoto::IsValidDxbcContainer(foreignHeader.data(), foreignHeader.size()),
        "24-byte foreign-header cache rejected");

    // 2. End-to-end DX11 CustomShader::compile + substantiate with Unicode/Chinese
    //    spaced path and same-timestamp 24-byte foreign-header .cs_5_0.8000.bin.
    wchar_t executable[MAX_PATH] = {};
    check(GetModuleFileNameW(nullptr, executable, MAX_PATH) != 0, "locate test exe for shader cache test");
    const fs::path exeDir = fs::path(executable).parent_path();
    const std::wstring modRelDir = L"\x5361\x8299\x5361 \x6bd4\x57fa\x5c3c\x6cf3\x88c5_cache_" +
        std::to_wstring(GetCurrentProcessId());
    const fs::path modDir = exeDir / modRelDir;
    const fs::path shaderDir = modDir / L"Shader";
    std::error_code ec;
    fs::remove_all(modDir, ec);
    check(fs::create_directories(shaderDir, ec) && !ec, "create Unicode spaced shader test dir");

    struct CleanupGuard {
        fs::path dir;
        HINSTANCE prevMod = migoto_handle;
        bool prevCache = G->CACHE_SHADERS;
        ~CleanupGuard() {
            migoto_handle = prevMod;
            G->CACHE_SHADERS = prevCache;
            std::error_code cleanupEc;
            fs::remove_all(dir, cleanupEc);
        }
    } cleanup{modDir};

    const fs::path hlslPath = shaderDir / L"LegMatchTest.hlsl";
    const fs::path binPath = shaderDir / L"LegMatchTest.cs_5_0.8000.bin";
    const std::string hlslSource =
        "Texture2DArray<float4> reflections : register(t0);\n"
        "cbuffer KafkaLegMaterial : register(b0) { uint4 source[172]; };\n"
        "RWBuffer<uint4> outputData : register(u0);\n"
        "groupshared uint found;\n"
        "[numthreads(192,1,1)]\n"
        "void main(uint i : SV_GroupIndex)\n"
        "{\n"
        "    if (i == 0u) found = 0xffffffffu;\n"
        "    GroupMemoryBarrierWithGroupSync();\n"
        "    uint w, h, layers, mips;\n"
        "    reflections.GetDimensions(0, w, h, layers, mips);\n"
        "    if (i < layers && w == h) InterlockedMin(found, i);\n"
        "    GroupMemoryBarrierWithGroupSync();\n"
        "    if (i >= 172u) return;\n"
        "    uint4 d = source[i];\n"
        "    if (i == 10u) d.x = found;\n"
        "    outputData[i] = d;\n"
        "}\n";
    write_bytes(hlslPath, hlslSource);

    // Build a realistic 24-byte-prefixed foreign .bin file carrying valid DXBC
    // after the 24-byte header and the EXACT SAME LastWriteTime as the .hlsl.
    ComPtr<ID3DBlob> referenceBlob;
    check(SUCCEEDED(D3DCompile(hlslSource.data(), hlslSource.size(), "C:\\__ref__.hlsl",
        nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &referenceBlob, nullptr)) && referenceBlob, "compile reference DXBC for foreign cache fixture");
    std::string foreignBin(24 + referenceBlob->GetBufferSize(), '\0');
    const uint64_t ver = 1, hashVal = 0x08a27e40e87c36a6ULL, payloadLen = referenceBlob->GetBufferSize();
    std::memcpy(&foreignBin[0], &ver, sizeof(ver));
    std::memcpy(&foreignBin[8], &hashVal, sizeof(hashVal));
    std::memcpy(&foreignBin[16], &payloadLen, sizeof(payloadLen));
    std::memcpy(&foreignBin[24], referenceBlob->GetBufferPointer(), referenceBlob->GetBufferSize());
    write_bytes(binPath, foreignBin);

    FILETIME hlslTime = {};
    {
        HANDLE hf = CreateFileW(hlslPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(hf != INVALID_HANDLE_VALUE && GetFileTime(hf, nullptr, nullptr, &hlslTime),
            "read HLSL timestamp");
        CloseHandle(hf);
        HANDLE bf = CreateFileW(binPath.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(bf != INVALID_HANDLE_VALUE && SetFileTime(bf, nullptr, nullptr, &hlslTime),
            "match foreign .bin timestamp to .hlsl");
        CloseHandle(bf);
    }

    wchar_t sysDir[MAX_PATH] = {};
    check(GetSystemDirectoryW(sysDir, MAX_PATH) != 0, "GetSystemDirectoryW for shader substantiate test");
    ScopedModuleHandle d3d11Mod(LoadLibraryW((fs::path(sysDir) / L"d3d11.dll").c_str()));
    check(d3d11Mod.get() != nullptr, "load system d3d11.dll for shader substantiate test");
    auto createDevice = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
        GetProcAddress(d3d11Mod.get(), "D3D11CreateDevice"));
    ComPtr<ID3D11Device> rawDev;
    ComPtr<ID3D11DeviceContext> rawCtx;
    check(createDevice && SUCCEEDED(createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &rawDev, nullptr, &rawCtx)), "create WARP device for shader substantiate test");

    migoto_handle = nullptr;
    G->CACHE_SHADERS = true;
    const std::wstring nsPath = modRelDir + L"\\";
    const std::wstring sectionName = L"customshaderkafkalegmatchtest";
    wchar_t relShader[] = L"Shader\\LegMatchTest.hlsl";

    CustomShader firstCompile;
    check(!firstCompile.compile('c', relShader, &sectionName, &nsPath),
        "CustomShader::compile discards 24-byte foreign .bin and compiles HLSL from source");
    check(firstCompile.cs_bytecode != nullptr &&
        migoto::IsValidDxbcContainer(firstCompile.cs_bytecode->GetBufferPointer(),
            firstCompile.cs_bytecode->GetBufferSize()),
        "compiled bytecode is valid raw DXBC");
    firstCompile.substantiate(rawDev.Get());
    check(firstCompile.cs != nullptr,
        "CustomShader::substantiate creates valid ID3D11ComputeShader on WARP");

    // Verify rewritten cache file is valid raw DXBC and loads cleanly on second compile.
    const std::string rewrittenBin = read_bytes(binPath);
    check(migoto::IsValidDxbcContainer(rewrittenBin.data(), rewrittenBin.size()),
        "cache_shaders=1 overwrote incompatible .bin with valid raw DXBC");
    CustomShader cachedCompile;
    check(!cachedCompile.compile('c', relShader, &sectionName, &nsPath),
        "second CustomShader::compile loads valid raw DXBC from cache");
    cachedCompile.substantiate(rawDev.Get());
    check(cachedCompile.cs != nullptr,
        "cached raw DXBC creates valid ID3D11ComputeShader on WARP");

    rawCtx.Reset();
    rawDev.Reset();
}

} // namespace

static SSMTOverlayText::Message format_overlay_test_narrow(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    auto msg = SSMTOverlayText::Format(fmt, ap);
    va_end(ap);
    return msg;
}

void test_dx11_ssmt_integration_regression()
{
    ScopedTestDir fixture;
    test_ssmt_settings_inplace_merge_backup_and_lock(fixture.dir);
    test_ssmt_settings_legacy_encodings_hardlink_and_equals_key(fixture.dir);
    test_hidden_immutable_root_and_junction(fixture.dir);
    test_ssmt_bridge_safe_without_host();
    test_dx11_extended_interop_and_swapchain_getdevice();
    test_dx11_multi_device_iniparams_and_frame_commands();
    test_dx11_stale_swapchain_does_not_starve_f10_reload(fixture.dir);
    test_dx11_foreign_bin_cache_discarded_and_hlsl_compiled();
    check(SSMTOverlayText::ValidateTranslationFormatSpecifiers(),
        "all SSMTOverlayText Chinese translations match English printf specifier order/types");
    {
        const auto clearedMsg = format_overlay_test_narrow(
            "> Cleared %u unknown user settings from %ls\n", 7u, L"d3dx_user.ini");
        check(clearedMsg.english.find(L"7") != std::wstring::npos &&
            clearedMsg.english.find(L"d3dx_user.ini") != std::wstring::npos &&
            clearedMsg.chinese.find(L"7") != std::wstring::npos &&
            clearedMsg.chinese.find(L"d3dx_user.ini") != std::wstring::npos,
            "Cleared %u unknown user settings from %ls formats safely in both English and Chinese");
    }
    check(SSMTOverlayText::Configure(L"zh-CN") && SSMTOverlayText::UseChinese(), "overlay_language=zh-CN enables Chinese");
    check(SSMTOverlayText::Configure(L"en") && !SSMTOverlayText::UseChinese(), "overlay_language=en disables Chinese");
    check(SSMTOverlayText::Configure(L"auto", MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED)) && SSMTOverlayText::UseChinese(), "overlay_language=auto follows zh-CN UI");
    check(!SSMTOverlayText::Configure(L"invalid-lang"), "unknown overlay_language returns false");
    SSMTOverlayText::Configure(L"auto");
    std::puts("PASS: DX11 SSMT integration (backup-merged persistence, cross-process lock, hidden junction root, bridge, D3D11.5/DXGI1.5 interop, multi-device IniParams & frame commands)");
}

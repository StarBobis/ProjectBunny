#include "DLLMainHook.h"
#include "Globals.h"
#include "IniHandler.h"
#include "SSMTBridge.h"
#include "../common/SSMTPersistentSettings.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>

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

    // 2. Identical save is a clean no-op.
    const auto noop = SSMTSettings::Save(userIni.wstring(), active, &excluded);
    check(noop.success && !noop.changed, "identical save reports changed=false");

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
    ScopedJunctionConfigFixture fixture(root);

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

} // namespace

void test_dx11_ssmt_integration_regression()
{
    ScopedTestDir fixture;
    test_ssmt_settings_inplace_merge_backup_and_lock(fixture.dir);
    test_hidden_immutable_root_and_junction(fixture.dir);
    test_ssmt_bridge_safe_without_host();
    std::puts("PASS: DX11 SSMT integration (backup-merged persistence, cross-process lock, hidden junction root, bridge)");
}

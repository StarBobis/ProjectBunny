#include "Logging.h"
#include "CommandList.h"
#include "IniHandler.h"
#include "HackerContext.h"
#include "ExpressionFunctions.h"
#include "tests/IniEarlySettingsCases.h"
#include "globals.h"
#include "Input.h"
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
class ConfigGenerationFiles {
public:
    HINSTANCE module = migoto_handle;
    LogVerbosity log_level = gLogVerbosity;
    bool log_debug = gLogDebug;
    bool warnings = G->gShowWarnings;
    std::wstring user = G->user_config;
    int dirty = G->user_config_dirty;
    bool saved_resize = G->allow_buffer_resize;
    bool saved_offsets = G->patch_cb_offsets, saved_custom_data = G->disassemble_undecipherable_custom_data;
    bool saved_cache = G->CACHE_SHADERS, saved_signatures = G->assemble_signature_comments;
    int saved_includes = G->recursive_include;
    bool initialized = G->gConfigInitialized;
    bool foreground = G->check_foreground_window, disabled = G->disable_input, input_initialized = G->disable_input_initialized;
    InputDisableScope input_scope = G->input_disable_scope;
    UINT hunting = G->hunting;
    bool runtime_optimizations = G->mod_runtime_optimizations.load(), short_circuit = G->expression_short_circuit.load();
    bool automatic = G->clear_unknown_settings, clear = G->clear_saved_persist_vars;
    std::filesystem::path config, settings;
    ConfigGenerationFiles()
    {
        wchar_t executable[MAX_PATH] = {};
        check(GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0, "locate parser fixture executable");
        const auto directory = std::filesystem::path(executable).parent_path();
        bool in_build = false;
        for (const auto& part : directory) in_build |= _wcsicmp(part.c_str(), L"build") == 0;
        check(in_build, "parser fixture must stay under build");
        config = directory / L"d3dx.ini";
        settings = directory / (L"config_generation_" + std::to_wstring(GetCurrentProcessId()) + L".ini");
        check(!std::filesystem::exists(settings), "refuse existing parser settings fixture");
        HANDLE file = CreateFileW(config.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(file != INVALID_HANDLE_VALUE, "refuse existing parser configuration");
        CloseHandle(file); migoto_handle = nullptr;
    }
    ~ConfigGenerationFiles()
    {
        ClearKeyBindings();
        G->constants_command_list.clear(); G->post_constants_command_list.clear();
        registered_command_lists.clear();
        explicitCommandListSections.clear(); customResourcePools.clear(); customResources.clear();
        persistent_variables.clear(); command_list_globals.clear();
        migoto_handle = module; gLogVerbosity = log_level; gLogDebug = log_debug;
        G->allow_buffer_resize = saved_resize;
        G->check_foreground_window = foreground; G->disable_input = disabled; G->disable_input_initialized = input_initialized;
        G->input_disable_scope = input_scope; G->hunting = hunting;
        G->patch_cb_offsets = saved_offsets; G->disassemble_undecipherable_custom_data = saved_custom_data;
        G->CACHE_SHADERS = saved_cache; G->assemble_signature_comments = saved_signatures; G->recursive_include = saved_includes;
        G->mod_runtime_optimizations = runtime_optimizations; G->expression_short_circuit = short_circuit;
        G->gShowWarnings = warnings; G->user_config = user;
        G->user_config_dirty = dirty; G->gConfigInitialized = initialized;
        G->clear_unknown_settings = automatic; G->clear_saved_persist_vars = clear;
        DeleteFileW(config.c_str()); DeleteFileW(settings.c_str());
    }
    void load(const char* constants)
    {
        std::ofstream file(config, std::ios::binary | std::ios::trunc);
        file << "[Logging]\ncalls=0\nshow_warnings=0\n[System]\nskip_early_includes_load=0\n"
            << migoto::tests::earlySystemInput << "[Hunting]\nhunting=1\n" << migoto::tests::earlyRepeat
            << "[Rendering]\nallow_buffer_resize=$round4_generation\n[Include]\nuser_config=" << settings.filename().string()
            << "\n[Constants]\n" << migoto::tests::earlyDeclaration << constants
            << "[PoolRound4Generation]\npool_size=$round4_size\npool_variable_default_value=$round4_size+2\n"
               "[ResourceRound4Generation]\nwidth=$round4_size+4\n";
        file.close(); check(file.good(), "write owned parser config");
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, config.c_str());
        ClearKeyBindings();
        const auto samples = GetExpressionRandomSampleCount();
        LoadConfigFile();
        check(!G->check_foreground_window && G->clear_unknown_settings && !G->disable_input &&
            GetExpressionRandomSampleCount() == samples, "early settings default before sampling or accessing Mod variables");
    }
};
} // namespace
void test_dx11_round4_config_regression()
{
    ConfigGenerationFiles files;
    G->disable_input_initialized = false;
    files.load("global locked $round4_generation=0\nglobal locked $round4_size=3\n");
    const bool first = G->allow_buffer_resize;
    check(customResourcePools.at(L"poolround4generation").GetPoolSize() == 3 &&
        customResourcePools.at(L"poolround4generation").variable_template->fval == 5 &&
        customResources.at(L"resourceround4generation").override_width == 7,
        "resource and pool options after Constants read current-generation declarations");
    files.load("global locked $round4_generation=0\nglobal locked $round4_size=3\n");
    const bool repeated = G->allow_buffer_resize;
    std::fprintf(stderr, "round4 identical config loads: first_resize=%d second_resize=%d\n", first, repeated);
    files.load("global locked $round4_generation=0\nglobal locked $round4_size=5\n");
    check(customResourcePools.at(L"poolround4generation").GetPoolSize() == 5 &&
        customResourcePools.at(L"poolround4generation").variable_template->fval == 7 &&
        customResources.at(L"resourceround4generation").override_width == 9,
        "changed declarations refresh later resource/pool option snapshots on reload");
    check(first == repeated, "identical early options must not read the previous generation registry on reload");
    std::ofstream file(files.config, std::ios::trunc);
    file << "[Logging]\nlog_level=disabled\nshow_warnings=0\n[Include]\nuser_config=" << files.settings.filename().string() << "\n";
    const float last = migoto::tests::WriteEarlyReloadOptions(file);
    file.close(); check(file.good(), "write deterministic early option sequence");
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, files.config.c_str());
    ClearKeyBindings();
    const auto samples = GetExpressionRandomSampleCount();
    LoadConfigFile();
    check(G->check_foreground_window && G->clear_unknown_settings && G->mod_runtime_optimizations &&
        G->expression_short_circuit && command_list_globals.at(L"$early_sample").fval == last &&
        G->CACHE_SHADERS && G->assemble_signature_comments && G->recursive_include == 1 &&
        G->patch_cb_offsets && G->disassemble_undecipherable_custom_data &&
        GetExpressionRandomSampleCount() == samples + 11, "DX11 early settings execute in order before Constants");
    const auto listing = [&](const std::string& options, bool offsets, bool custom, const char *scenario) {
        std::ofstream(files.config, std::ios::trunc) << "[Logging]\nlog_level=disabled\nshow_warnings=0\n"
            "[System]\nskip_early_includes_load=0\n[Rendering]\n" << options;
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, files.config.c_str());
        ClearKeyBindings();
        const auto before = GetExpressionRandomSampleCount();
        LoadConfigFile();
        check(G->patch_cb_offsets == offsets && G->disassemble_undecipherable_custom_data == custom &&
            GetExpressionRandomSampleCount() == before, scenario);
    };
    listing("patch_assembly_cb_offsets=true\npatch_assembly_cb_offsets=false\n"
        "disassemble_undecipherable_custom_data=\ndisassemble_undecipherable_custom_data=true\n", true, true, "DX11 retains the first nonempty root listing option");
    listing("patch_assembly_cb_offsets=invalid\npatch_assembly_cb_offsets=true\n"
        "disassemble_undecipherable_custom_data=invalid\ndisassemble_undecipherable_custom_data=true\n", false, false, "DX11 retains the invalid first root listing option");
    std::ofstream(files.settings, std::ios::trunc) << "namespace=ListingOverride\n[Rendering]\n"
        "patch_assembly_cb_offsets=true\npatch_assembly_cb_offsets=false\ndisassemble_undecipherable_custom_data=true\n";
    listing("patch_assembly_cb_offsets=true\ndisassemble_undecipherable_custom_data=false\n"
        "[Include]\ninclude=" + files.settings.filename().string() + "\n", false, true, "DX11 applies the last included global listing option");
}

// A fresh process for each case: the DX12 teardown reservation is one-shot.
#include "../../common/SSMTPersistentSettings.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

namespace fs = std::filesystem;

static std::string Read(const fs::path& file)
{
    std::ifstream input(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

static int Check(const fs::path& dir, const std::string& mode)
{
    using namespace SSMTSettings;
    const auto target = dir / L"settings.ini";
    const auto path = target.wstring();
    if (mode != "unavailable" && (!ReserveExitFilenames() || ReserveExitFilenames()))
        return 2;

    if (mode == "create") {
        BeginExitSave();
        const auto saved = Save(path, {{L"$variant", 1.0f}});
        return saved.success && saved.changed && Read(target).find("$variant") != std::string::npos ? 0 : 3;
    }

    std::ofstream(target, std::ios::binary) << "; keep\r\n[Constants]\r\n$extra=7\r\n";
    for (int i = 0; i < 4; ++i) {
        const auto saved = Save(path, {{L"$variant", static_cast<float>(i)}});
        if (!saved.success || !saved.changed)
            return 4;
    }
    const auto original = Read(target);
    BeginExitSave();
    // Another ordinary writer must never consume the final writer's slots.
    bool ok = false;
    std::thread writer([&] {
        const auto other = (dir / L"other.ini").wstring();
        ok = Save(other, {{L"$variant", 1.0f}}).success && Save(other, {{L"$variant", 2.0f}}).success;
    });
    writer.join();
    if (!ok)
        return 5;
    const auto same = Save(path, {{L"$variant", 3.0f}});
    if (!same.success || same.changed || Read(target) != original)
        return 6;
    const auto saved = Save(path, {{L"$variant", 4.0f}});
    if (mode == "unavailable")
        return !saved.success && saved.error == ERROR_INVALID_FUNCTION && Read(target) == original ? 0 : 7;
    const auto updated = Read(target);
    if (!saved.success || !saved.changed || updated == original || Read(saved.backup_path) != original ||
        updated.find("; keep") == std::string::npos || updated.find("$extra=7") == std::string::npos)
        return 8;
    const auto exhausted = Save(path, {{L"$variant", 5.0f}});
    if (exhausted.success || exhausted.error != ERROR_INVALID_FUNCTION || Read(target) != updated)
        return 9;
    BeginExitSave();
    return !Save(path, {{L"$variant", 6.0f}}).success && Read(target) == updated ? 0 : 10;
}

int main(int argc, char** argv)
{
    const auto dir = fs::temp_directory_path() / (L"pb-exit-" + std::to_wstring(GetCurrentProcessId()));
    if (argc != 2 || !fs::create_directory(dir))
        return 1;
    const int status = Check(dir, argv[1]);
    fs::remove_all(dir);
    return status;
}

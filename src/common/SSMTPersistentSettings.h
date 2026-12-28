#pragma once

#include <windows.h>

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

struct SSMTLibraryCapabilitiesV1 {
    char magic[16];
    unsigned int struct_size;
    unsigned int version;
    unsigned int flags;
    unsigned int reserved;
};
static_assert(sizeof(SSMTLibraryCapabilitiesV1) == 32, "SSMTLibraryCapabilitiesV1 layout");

namespace SSMTSettings {

using Values = std::vector<std::pair<std::wstring, float>>;

struct Result {
    bool success = false;
    bool changed = false;
    bool preserved_unparsed = false;
    DWORD error = ERROR_SUCCESS;
    std::wstring backup_path;
    std::wstring temporary_path;
};

#if defined(MIGOTO_DX) && MIGOTO_DX == 12
// Reserve once before registering the DX12 normal-exit callback.
// BeginExitSave permanently switches the calling thread to the reserved
// names. A missing or exhausted reservation fails without a late RNG call.
bool ReserveExitFilenames() noexcept;
void BeginExitSave() noexcept;
#endif

// In-place merge into [Constants]: updates matching active keys, preserves
// unknown keys, comments, non-[Constants] sections, and unparsed lines verbatim,
// coordinates via the cross-process Local\SSMT.UserSettings.v1.<sha256> mutex,
// and writes a content-addressed .ssmt-backup-<sha256> before replacement.
// Optional excluded keys (normalized lowercase) are removed from [Constants].
Result Save(
    const std::wstring& path,
    const Values& active,
    const std::unordered_set<std::wstring>* excluded = nullptr,
    bool pruneUnlistedConstants = false);

// Explicit user reset: acquires the same cross-process mutex, writes a
// verifiable .ssmt-backup-<sha256>, and deletes the target file.
Result Reset(const std::wstring& path);

// Computes the canonical lock mutex name for a resolved path (exposed for tests).
std::wstring BuildLockNameForTesting(const std::wstring& path);

#ifdef SSMT_SETTINGS_TESTING
using FaultHook = bool (*)(const char* checkpoint);
void SetFaultHook(FaultHook hook);
#endif

} // namespace SSMTSettings

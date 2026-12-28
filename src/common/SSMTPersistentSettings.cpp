#include "SSMTPersistentSettings.h"

#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>

#ifdef _USRDLL
// Static PE capability declaration (not a function or plugin ABI). Readers parse
// the PE export table without executing the DLL.
extern "C" __declspec(dllexport) const SSMTLibraryCapabilitiesV1 SSMT_ModLibraryCapabilitiesV1 = {
    "SSMTLIBCAPS1",
    32,
    1,
    7, // bit0: unknown variable preservation, bit1: backup-merged save, bit2: recursive dual loading roots
    0
};
#endif

namespace SSMTSettings {
namespace {

constexpr DWORD kMaxBytes = 16 * 1024 * 1024;

struct Failure {
    DWORD error;
};

void Require(bool condition, DWORD error)
{
    if (!condition)
        throw Failure{error};
}

void Win32(bool condition)
{
    if (!condition)
        throw Failure{GetLastError()};
}

class Handle {
public:
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle = INVALID_HANDLE_VALUE) : value(handle) {}
    ~Handle() { Close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(other.value) { other.value = INVALID_HANDLE_VALUE; }
    void Close()
    {
        if (value != INVALID_HANDLE_VALUE && value != nullptr)
            CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
    bool Valid() const { return value != INVALID_HANDLE_VALUE && value != nullptr; }
};

struct AlgorithmGuard {
    BCRYPT_ALG_HANDLE handle = nullptr;
    ~AlgorithmGuard()
    {
        if (handle)
            BCryptCloseAlgorithmProvider(handle, 0);
    }
};

struct ActiveValueEntry {
    std::string name;
    std::string text;
    bool seen = false;
};

struct ParsedLine {
    std::string text;
    std::string ending;
    bool constants = false;
};

struct OrdinalLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const
    {
        return CompareStringOrdinal(
            a.data(), static_cast<int>(a.size()),
            b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
    }
};

std::wstring Hex(const unsigned char* bytes, size_t count)
{
    const wchar_t digits[] = L"0123456789abcdef";
    std::wstring result;
    result.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}

std::wstring Hash(const void* data, size_t size)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    Require(
        BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
        ERROR_INVALID_FUNCTION);
    AlgorithmGuard guard{algorithm};
    unsigned char digest[32] = {};
    Require(
        size <= MAXDWORD &&
        BCryptHash(
            algorithm, nullptr, 0,
            reinterpret_cast<PUCHAR>(const_cast<void*>(data)),
            static_cast<ULONG>(size), digest, sizeof(digest)) >= 0,
        ERROR_INVALID_DATA);
    return Hex(digest, sizeof(digest));
}

#if defined(MIGOTO_DX) && MIGOTO_DX == 12
// The final DX12 save may run after the system RNG has started teardown.
// Reserve independent 128-bit names for WriteNew and ReplaceFileW. Only
// the thread running the normal exit callback can use this one-shot pool.
enum class PoolState { Empty, Filling, Ready, Claimed };
std::atomic<PoolState> exitPool{PoolState::Empty};
constexpr unsigned kSuffixCount = 2;
unsigned char exitNames[kSuffixCount][16]{};
thread_local unsigned nextExitName = 0; // zero denotes an ordinary save
#endif

std::wstring RandomHex()
{
#if defined(MIGOTO_DX) && MIGOTO_DX == 12
    if (nextExitName != 0) {
        Require(nextExitName <= kSuffixCount, ERROR_INVALID_FUNCTION);
        const auto& name = exitNames[nextExitName - 1];
        ++nextExitName;
        return Hex(name, sizeof(name));
    }
#endif
    unsigned char bytes[16] = {};
    Require(
        BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0,
        ERROR_INVALID_FUNCTION);
    return Hex(bytes, sizeof(bytes));
}

bool IsDisallowedReparsePoint(HANDLE handle, DWORD attributes)
{
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    FILE_ATTRIBUTE_TAG_INFO tagInfo = {};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tagInfo, sizeof(tagInfo)))
        return true;
    return tagInfo.ReparseTag == IO_REPARSE_TAG_SYMLINK ||
        tagInfo.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT;
}

std::wstring Canonical(const std::wstring& path)
{
    std::vector<wchar_t> full(32768);
    DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    Win32(size != 0);
    Require(size < full.size(), ERROR_FILENAME_EXCED_RANGE);
    std::wstring absolute(full.data(), size);
    const size_t separator = absolute.find_last_of(L"\\/");
    Require(separator != std::wstring::npos, ERROR_INVALID_NAME);
    const std::wstring leaf = absolute.substr(separator + 1);
    Require(!leaf.empty() && leaf.find(L':') == std::wstring::npos, ERROR_INVALID_NAME);

    // Resolve existing files to their real long filename so 8.3 aliases share the same lock.
    Handle existing(CreateFileW(
        absolute.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (existing.Valid()) {
        BY_HANDLE_FILE_INFORMATION info = {};
        Win32(GetFileInformationByHandle(existing.value, &info) != 0);
        Require(
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !IsDisallowedReparsePoint(existing.value, info.dwFileAttributes),
            ERROR_ACCESS_DENIED);
        size = GetFinalPathNameByHandleW(
            existing.value, full.data(), static_cast<DWORD>(full.size()), FILE_NAME_NORMALIZED);
        Win32(size != 0);
        Require(size < full.size(), ERROR_FILENAME_EXCED_RANGE);
        return std::wstring(full.data(), size);
    }
    Require(GetLastError() == ERROR_FILE_NOT_FOUND, GetLastError());
    std::wstring parent = absolute.substr(0, separator + 1);
    Handle directory(CreateFileW(
        parent.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    Win32(directory.Valid());
    size = GetFinalPathNameByHandleW(
        directory.value, full.data(), static_cast<DWORD>(full.size()), FILE_NAME_NORMALIZED);
    Win32(size != 0);
    Require(size < full.size(), ERROR_FILENAME_EXCED_RANGE);
    parent.assign(full.data(), size);
    if (parent.back() != L'\\')
        parent += L'\\';
    return parent + leaf;
}

std::wstring MutexNameFromCanonical(const std::wstring& canonical)
{
    const int length = LCMapStringEx(
        LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
        canonical.c_str(), static_cast<int>(canonical.size()),
        nullptr, 0, nullptr, nullptr, 0);
    Win32(length != 0);
    std::wstring folded(length, L'\0');
    Win32(LCMapStringEx(
        LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
        canonical.c_str(), static_cast<int>(canonical.size()),
        &folded[0], length, nullptr, nullptr, 0) != 0);
    return L"Local\\SSMT.UserSettings.v1." + Hash(folded.data(), folded.size() * sizeof(wchar_t));
}

class FileLock {
    Handle mutex;
    bool owned = false;
public:
    explicit FileLock(const std::wstring& canonical)
    {
        const std::wstring name = MutexNameFromCanonical(canonical);
        mutex.value = CreateMutexW(nullptr, FALSE, name.c_str());
        Win32(mutex.Valid());
        const DWORD wait = WaitForSingleObject(mutex.value, 0);
        Require(
            wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED,
            wait == WAIT_TIMEOUT ? ERROR_BUSY : GetLastError());
        owned = true;
    }
    ~FileLock()
    {
        if (owned)
            ReleaseMutex(mutex.value);
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
};

struct ExistingFile {
    Handle handle;
    bool exists = false;
    BY_HANDLE_FILE_INFORMATION identity = {};
    std::string bytes;

    explicit ExistingFile(const std::wstring& path, DWORD access = GENERIC_READ)
        : handle(CreateFileW(
            path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr))
    {
        if (!handle.Valid()) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND)
                return;
            throw Failure{error};
        }
        exists = true;
        Win32(GetFileInformationByHandle(handle.value, &identity) != 0);
        Require(
            !(identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !IsDisallowedReparsePoint(handle.value, identity.dwFileAttributes),
            ERROR_ACCESS_DENIED);
        if (identity.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            // Benign cloud/storage reparse point (e.g. OneDrive, CompactOS WOF, Dedup):
            // reopen without FILE_FLAG_OPEN_REPARSE_POINT so Windows hydrates the content.
            handle.Close();
            handle.value = CreateFileW(
                path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            Win32(handle.Valid());
            Win32(GetFileInformationByHandle(handle.value, &identity) != 0);
            Require(!(identity.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY), ERROR_ACCESS_DENIED);
        }
        Require(identity.nFileSizeHigh == 0 && identity.nFileSizeLow <= kMaxBytes, ERROR_FILE_TOO_LARGE);
        bytes.resize(identity.nFileSizeLow);
        DWORD done = 0;
        while (done < bytes.size()) {
            DWORD read = 0;
            Win32(ReadFile(
                handle.value, &bytes[done],
                static_cast<DWORD>(bytes.size()) - done, &read, nullptr) != 0);
            Require(read != 0, ERROR_HANDLE_EOF);
            done += read;
        }
    }
};

void VerifySameFile(const ExistingFile& original, const std::wstring& path)
{
    ExistingFile current(path);
    Require(original.exists == current.exists, ERROR_FILE_INVALID);
    if (!original.exists)
        return;
    const auto& a = original.identity;
    const auto& b = current.identity;
    Require(
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh &&
        a.nFileIndexLow == b.nFileIndexLow &&
        original.bytes == current.bytes,
        ERROR_FILE_INVALID);
}

void WriteNew(const std::wstring& path, const std::string& bytes)
{
    Handle output(CreateFileW(
        path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    Win32(output.Valid());
    DWORD written = 0;
    while (written < bytes.size()) {
        DWORD count = 0;
        Win32(WriteFile(
            output.value, bytes.data() + written,
            static_cast<DWORD>(bytes.size()) - written, &count, nullptr) != 0);
        Require(count != 0, ERROR_WRITE_FAULT);
        written += count;
    }
    Win32(FlushFileBuffers(output.value) != 0);
}

std::wstring CreateBackup(const std::wstring& path, const std::string& bytes)
{
    const std::wstring backup = path + L".ssmt-backup-" + Hash(bytes.data(), bytes.size());
    ExistingFile prior(backup);
    if (prior.exists)
        Require(prior.bytes == bytes, ERROR_FILE_INVALID);
    else
        WriteNew(backup, bytes);
    return backup;
}

std::string Trim(std::string text)
{
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos)
        return {};
    return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}

std::wstring Wide(const std::string& text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0);
    Require(size != 0, ERROR_NO_UNICODE_TRANSLATION);
    std::wstring wide(size, L'\0');
    Win32(MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), &wide[0], size) != 0);
    return wide;
}

std::string Utf8(const std::wstring& text)
{
    Require(!text.empty(), ERROR_INVALID_NAME);
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    Require(size != 0, ERROR_NO_UNICODE_TRANSLATION);
    std::string bytes(size, '\0');
    Win32(WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), &bytes[0], size, nullptr, nullptr) != 0);
    return bytes;
}

std::wstring ToLowerAsciiOrWide(std::wstring text)
{
    std::transform(text.begin(), text.end(), text.begin(), ::towlower);
    return text;
}

bool IsValidFloatLiteral(const std::string& raw)
{
    const std::string trimmed = Trim(raw);
    if (trimmed.empty())
        return false;
    std::istringstream stream(trimmed);
    stream.imbue(std::locale::classic());
    double value = 0.0;
    stream >> value;
    return !stream.fail() && stream.eof() && std::isfinite(value);
}

bool EqualIgnoreCase(const std::string& a, const std::string& b)
{
    const auto wa = Wide(a);
    const auto wb = Wide(b);
    return CompareStringOrdinal(
        wa.data(), static_cast<int>(wa.size()),
        wb.data(), static_cast<int>(wb.size()), TRUE) == CSTR_EQUAL;
}

std::string DecodeExistingText(const std::string& raw, bool& transcoded)
{
    transcoded = false;
    if (raw.empty())
        return {};

    // Support legacy UTF-16LE / UTF-16BE d3dx_user.ini files (original bytes remain
    // backed up verbatim in .ssmt-backup-* before replacement).
    if (raw.size() >= 2 && (raw.size() % 2) == 0) {
        const auto b0 = static_cast<unsigned char>(raw[0]);
        const auto b1 = static_cast<unsigned char>(raw[1]);
        const bool utf16Le = (b0 == 0xFF && b1 == 0xFE);
        const bool utf16Be = (b0 == 0xFE && b1 == 0xFF);
        if (utf16Le || utf16Be) {
            const size_t wcharCount = (raw.size() - 2) / 2;
            std::wstring wide(wcharCount, L'\0');
            for (size_t i = 0; i < wcharCount; ++i) {
                const auto lo = static_cast<unsigned char>(raw[2 + i * 2]);
                const auto hi = static_cast<unsigned char>(raw[2 + i * 2 + 1]);
                const wchar_t ch = utf16Le
                    ? static_cast<wchar_t>(lo | (static_cast<unsigned int>(hi) << 8))
                    : static_cast<wchar_t>((static_cast<unsigned int>(lo) << 8) | hi);
                Require(ch != L'\0', ERROR_INVALID_DATA);
                wide[i] = ch;
            }
            transcoded = true;
            return wide.empty() ? std::string{} : Utf8(wide);
        }
    }

    Require(raw.find('\0') == std::string::npos, ERROR_INVALID_DATA);
    const int utf8Units = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (utf8Units > 0)
        return raw;

    // Legacy ANSI / GBK / system code page d3dx_user.ini: decode cleanly and
    // upgrade to UTF-8 while keeping the verbatim original in .ssmt-backup-*.
    int acpUnits = MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS,
        raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    DWORD acpFlags = MB_ERR_INVALID_CHARS;
    if (acpUnits <= 0) {
        acpFlags = 0;
        acpUnits = MultiByteToWideChar(
            CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    }
    Require(acpUnits > 0, ERROR_NO_UNICODE_TRANSLATION);
    std::wstring wide(static_cast<size_t>(acpUnits), L'\0');
    Win32(MultiByteToWideChar(
        CP_ACP, acpFlags,
        raw.data(), static_cast<int>(raw.size()), &wide[0], acpUnits) != 0);
    transcoded = true;
    return Utf8(wide);
}

size_t FindAssignmentEquals(
    const std::string& text,
    const std::map<std::wstring, ActiveValueEntry, OrdinalLess>& values,
    const std::unordered_set<std::wstring>* excluded)
{
    const size_t firstEq = text.find('=');
    if (firstEq == std::string::npos)
        return std::string::npos;

    auto evaluateSplit = [&](size_t eq, bool& matchedKey, bool& validFloat) {
        matchedKey = false;
        validFloat = false;
        const std::wstring key = Wide(Trim(text.substr(0, eq)));
        if (key.empty())
            return;
        if ((excluded && excluded->find(ToLowerAsciiOrWide(key)) != excluded->end()) ||
            values.find(key) != values.end()) {
            matchedKey = true;
        }
        const auto comment = text.find(';', eq + 1);
        const std::string rhs = comment == std::string::npos
            ? text.substr(eq + 1)
            : text.substr(eq + 1, comment - (eq + 1));
        validFloat = IsValidFloatLiteral(rhs);
    };

    bool matchedKey = false;
    bool validFloat = false;
    evaluateSplit(firstEq, matchedKey, validFloat);
    if (matchedKey || validFloat)
        return firstEq;

    // Support mod directory/file namespaces that themselves contain '='.
    size_t bestFloatEq = std::string::npos;
    for (size_t eq = text.find('=', firstEq + 1); eq != std::string::npos; eq = text.find('=', eq + 1)) {
        evaluateSplit(eq, matchedKey, validFloat);
        if (matchedKey)
            return eq;
        if (validFloat)
            bestFloatEq = eq;
    }
    return bestFloatEq != std::string::npos ? bestFloatEq : firstEq;
}

std::string Merge(
    const std::string& oldRaw,
    const Values& active,
    const std::unordered_set<std::wstring>* excluded,
    bool pruneUnlistedConstants,
    bool& opaque)
{
    bool transcoded = false;
    const std::string old = DecodeExistingText(oldRaw, transcoded);
    if (transcoded)
        opaque = true;

    std::map<std::wstring, ActiveValueEntry, OrdinalLess> values;
    Require(active.size() <= 100000, ERROR_FILE_TOO_LARGE);
    for (const auto& entry : active) {
        if (excluded && excluded->find(ToLowerAsciiOrWide(entry.first)) != excluded->end())
            continue;
        std::string name = Utf8(entry.first);
        // Path namespaces may contain [], ;, #, =; keys starting with '$' are never
        // section headers or comments. Reject only line-breaking or NUL characters.
        Require(
            name.size() > 1 && name.front() == '$' && name.find('\0') == std::string::npos &&
            name.find_first_of("\r\n") == std::string::npos && Trim(name) == name,
            ERROR_INVALID_DATA);
        std::ostringstream value;
        value.imbue(std::locale::classic());
        value << std::setprecision(9) << entry.second;
        auto inserted = values.emplace(entry.first, ActiveValueEntry{name, value.str(), false});
        if (!inserted.second)
            inserted.first->second = ActiveValueEntry{name, value.str(), false};
    }

    std::vector<ParsedLine> lines;
    bool constants = false;
    bool found = false;
    size_t lastEnd = 0;
    const std::string newline = old.find("\r\n") == std::string::npos ? "\n" : "\r\n";

    for (size_t start = 0; start < old.size();) {
        const size_t end = old.find('\n', start);
        const size_t next = end == std::string::npos ? old.size() : end + 1;
        size_t contentEnd = end == std::string::npos ? old.size() : end;
        if (contentEnd > start && old[contentEnd - 1] == '\r')
            --contentEnd;
        std::string text = old.substr(start, contentEnd - start);
        std::string trimmed = Trim(text);
        if (start == 0 && trimmed.compare(0, 3, "\xef\xbb\xbf") == 0)
            trimmed.erase(0, 3);

        bool dropLine = false;
        if (!trimmed.empty() && trimmed.front() == '[') {
            if (constants)
                lastEnd = lines.size();
            const auto close = trimmed.find(']');
            constants = close != std::string::npos && EqualIgnoreCase(Trim(trimmed.substr(1, close - 1)), "Constants");
            found |= constants;
            opaque |= close == std::string::npos;
        } else if (constants && !trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#') {
            const auto equal = FindAssignmentEquals(text, values, excluded);
            if (equal != std::string::npos) {
                const std::wstring key = Wide(Trim(text.substr(0, equal)));
                if (excluded && excluded->find(ToLowerAsciiOrWide(key)) != excluded->end()) {
                    dropLine = true;
                } else {
                    auto current = values.find(key);
                    if (current != values.end()) {
                        const auto comment = text.find(';', equal + 1);
                        const std::string suffix = comment == std::string::npos ? "" : " " + text.substr(comment);
                        const size_t indentEnd = text.find_first_not_of(" \t");
                        const std::string indent = indentEnd == std::string::npos ? "" : text.substr(0, indentEnd);
                        text = indent + current->second.name + " = " + current->second.text + suffix;
                        current->second.seen = true;
                    } else if (!key.empty() && key.front() == L'$') {
                        const auto comment = text.find(';', equal + 1);
                        const std::string rhs = comment == std::string::npos
                            ? text.substr(equal + 1)
                            : text.substr(equal + 1, comment - (equal + 1));
                        if (pruneUnlistedConstants || !IsValidFloatLiteral(rhs)) {
                            dropLine = true;
                            opaque = true;
                        }
                    }
                }
            } else {
                opaque = true;
            }
        }
        if (!dropLine)
            lines.push_back({text, old.substr(contentEnd, next - contentEnd), constants});
        start = next;
    }
    if (constants)
        lastEnd = lines.size();

    std::string additions;
    for (const auto& item : values) {
        if (!item.second.seen)
            additions += item.second.name + " = " + item.second.text + newline;
    }

    std::string output;
    if (!found)
        lastEnd = lines.size();
    for (size_t i = 0; i <= lines.size(); ++i) {
        if (i == lastEnd && !additions.empty()) {
            if (!output.empty() && output.back() != '\n')
                output += newline;
            if (!found)
                output += "[Constants]" + newline;
            output += additions;
        }
        if (i < lines.size())
            output += lines[i].text + lines[i].ending;
    }
    Require(output.size() <= kMaxBytes, ERROR_FILE_TOO_LARGE);
    return output;
}

#ifdef SSMT_SETTINGS_TESTING
FaultHook gFaultHook = nullptr;
void Checkpoint(const char* name)
{
    if (gFaultHook && gFaultHook(name))
        throw Failure{ERROR_CANCELLED};
}
#else
void Checkpoint(const char*) {}
#endif

Result Execute(
    const std::wstring& input,
    const Values& active,
    const std::unordered_set<std::wstring>* excluded,
    bool pruneUnlistedConstants,
    bool reset)
{
    Result result;
    try {
        const auto path = Canonical(input);
        FileLock lock(path);
        ExistingFile original(path, reset ? GENERIC_READ | DELETE : GENERIC_READ);
        if (reset) {
            if (original.exists)
                result.backup_path = CreateBackup(path, original.bytes);
            Checkpoint("BackupDurable");
            if (original.exists) {
                VerifySameFile(original, path);
                FILE_DISPOSITION_INFO disposition = {TRUE};
                Win32(SetFileInformationByHandle(
                    original.handle.value, FileDispositionInfo,
                    &disposition, sizeof(disposition)) != 0);
            }
            result.changed = original.exists;
        } else {
            const auto output = Merge(original.bytes, active, excluded, pruneUnlistedConstants, result.preserved_unparsed);
            if (original.exists && output == original.bytes) {
                result.success = true;
                return result;
            }
            if (!original.exists && output.empty()) {
                result.success = true;
                return result;
            }
            if (original.exists)
                result.backup_path = CreateBackup(path, original.bytes);
            Checkpoint("BackupDurable");
            result.temporary_path = path + L".ssmt-write-" + RandomHex();
            WriteNew(result.temporary_path, output);
            Checkpoint("TemporaryDurable");
            Checkpoint("BeforeReplace");
            VerifySameFile(original, path);
            // Release our own read handle before ReplaceFileW / DeleteFileW(racedBackup)
            // so AV minifilters and non-NTFS volumes never hit self-sharing violations.
            original.handle.Close();
            if (original.exists) {
                const auto racedBackup = path + L".ssmt-replaced-" + RandomHex();
                if (!ReplaceFileW(
                        path.c_str(), result.temporary_path.c_str(),
                        racedBackup.c_str(), 0, nullptr, nullptr)) {
                    const DWORD replaceError = GetLastError();
                    if (replaceError == ERROR_NOT_SUPPORTED ||
                        replaceError == ERROR_INVALID_FUNCTION ||
                        replaceError == ERROR_INVALID_PARAMETER) {
                        // Volumes without ReplaceFileW support (e.g. FAT32/exFAT/network):
                        // backup_path is already durable, so atomic MoveFileExW replacement is safe.
                        Win32(MoveFileExW(
                            result.temporary_path.c_str(), path.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0);
                    } else {
                        DeleteFileW(result.temporary_path.c_str());
                        result.temporary_path.clear();
                        throw Failure{replaceError};
                    }
                } else {
                    result.changed = true;
                    const auto originalBackup = result.backup_path;
                    result.backup_path = racedBackup;
                    ExistingFile replaced(racedBackup);
                    if (replaced.bytes == original.bytes) {
                        result.backup_path = originalBackup;
                        replaced.handle.Close();
                        DeleteFileW(racedBackup.c_str());
                    } else {
                        result.backup_path = racedBackup;
                        result.preserved_unparsed = true;
                    }
                }
            } else {
                if (!MoveFileExW(
                        result.temporary_path.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
                    const DWORD moveError = GetLastError();
                    DeleteFileW(result.temporary_path.c_str());
                    result.temporary_path.clear();
                    throw Failure{moveError};
                }
            }
            result.temporary_path.clear();
            result.changed = true;
        }
        result.success = true;
    } catch (const Failure& failure) {
        result.error = failure.error;
    } catch (const std::bad_alloc&) {
        result.error = ERROR_NOT_ENOUGH_MEMORY;
    } catch (...) {
        result.error = ERROR_INVALID_DATA;
    }
    return result;
}

} // namespace

#if defined(MIGOTO_DX) && MIGOTO_DX == 12
bool ReserveExitFilenames() noexcept
{
    auto expected = PoolState::Empty;
    if (!exitPool.compare_exchange_strong(expected, PoolState::Filling))
        return false;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(exitNames), sizeof(exitNames),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        exitPool.store(PoolState::Empty);
        return false;
    }
    exitPool.store(PoolState::Ready);
    return true;
}

void BeginExitSave() noexcept
{
    auto expected = PoolState::Ready;
    nextExitName = exitPool.compare_exchange_strong(expected, PoolState::Claimed)
        ? 1 : kSuffixCount + 1;
}
#endif

Result Save(
    const std::wstring& path,
    const Values& active,
    const std::unordered_set<std::wstring>* excluded,
    bool pruneUnlistedConstants)
{
    return Execute(path, active, excluded, pruneUnlistedConstants, false);
}

Result Reset(const std::wstring& path)
{
    return Execute(path, {}, nullptr, false, true);
}

std::wstring BuildLockNameForTesting(const std::wstring& path)
{
    return MutexNameFromCanonical(Canonical(path));
}

#ifdef SSMT_SETTINGS_TESTING
void SetFaultHook(FaultHook hook)
{
    gFaultHook = hook;
}
#endif

} // namespace SSMTSettings

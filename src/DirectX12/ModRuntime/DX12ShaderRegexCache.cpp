#include "DX12ModRuntimeInternal.h"
#include "DX12ShaderRegexCache.h"
#include "ShaderDirectory.h"
#include "ShaderRegexCache.h"
#include "StagedFile.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "crc32c.h"
#include <bcrypt.h>
#ifndef PCRE2_CODE_UNIT_WIDTH
#define PCRE2_CODE_UNIT_WIDTH 8
#endif
#ifndef PCRE2_STATIC
#define PCRE2_STATIC
#endif
#include <pcre2.h>

namespace {
using Header = migoto::ShaderRegexCacheHeader;
// Bump when matching, disassembly or assembly semantics change. A single
// atomic record holds the matching groups and optional bytecode. V3 also
// carries the identity and game-side command groups of an eligible DXIL edit.
constexpr uint32_t dxbcFormatVersion = 1;
constexpr uint32_t dxilFormatVersion = 2;
constexpr uint32_t dxilPatchFormatVersion = 7;
constexpr uint64_t maxCachedBytecode = 128ull << 20;

uint32_t Append(uint32_t seed, const void *data, size_t bytes)
{
	return bytes ? crc32c_append(seed, static_cast<const uint8_t *>(data), bytes) : seed;
}

std::optional<DX12CacheDigest> Digest(const void *data, size_t size)
{
	DX12CacheDigest hash{};
	if (size > ULONG_MAX || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
		static_cast<PUCHAR>(const_cast<void *>(data)), static_cast<ULONG>(size), hash.data(), static_cast<ULONG>(hash.size())) < 0)
		return {};
	return hash;
}

constexpr std::string_view exportMark = " ProjectBunny DX12 ShaderRegex SHA256 ";

std::string ExportFooter(const DX12CacheDigest &digest, bool dxil)
{
	std::string footer = dxil ? "\n;" : "\n//";
	footer.append(exportMark);
	constexpr char hex[] = "0123456789abcdef";
	for (const auto byte : digest) {
		footer.push_back(hex[byte >> 4]);
		footer.push_back(hex[byte & 15]);
	}
	footer.push_back('\n');
	return footer;
}

// Verify against the same open handle that can mark the old file for deletion.
// A writer cannot change it between validation and publication. Reparse points,
// user-authored files, incomplete exports and hand-edited bodies are preserved.
bool IsOwnedExport(HANDLE file, bool dxil)
{
	BY_HANDLE_FILE_INFORMATION info{};
	LARGE_INTEGER length{};
	if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
		!GetFileSizeEx(file, &length))
		return false;
	const auto footerSize = ExportFooter({}, dxil).size();
	if (length.QuadPart <= static_cast<LONGLONG>(footerSize) || length.QuadPart > ULONG_MAX)
		return false;
	LARGE_INTEGER end{};
	end.QuadPart = -static_cast<LONGLONG>(footerSize);
	std::string footer(footerSize, '\0');
	DWORD read = 0;
	if (!SetFilePointerEx(file, end, nullptr, FILE_END) ||
		!ReadFile(file, footer.data(), static_cast<DWORD>(footer.size()), &read, nullptr) ||
		read != footer.size() || std::string_view(footer).substr(dxil ? 2 : 3, exportMark.size()) != exportMark ||
		!SetFilePointerEx(file, {}, nullptr, FILE_BEGIN))
		return false;
	BCRYPT_HASH_HANDLE hash = nullptr;
	if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) < 0)
		return false;
	std::array<unsigned char, 16384> buffer;
	auto remaining = static_cast<uint64_t>(length.QuadPart) - footerSize;
	while (remaining) {
		const auto count = static_cast<DWORD>((std::min)(remaining, static_cast<uint64_t>(buffer.size())));
		if (!ReadFile(file, buffer.data(), count, &read, nullptr) || read != count ||
			BCryptHashData(hash, buffer.data(), count, 0) < 0)
			break;
		remaining -= count;
	}
	DX12CacheDigest digest;
	const bool valid = !remaining && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
	BCryptDestroyHash(hash);
	return valid && footer == ExportFooter(digest, dxil);
}

// Rename the exact file that passed verification. The handle denies other
// writers and deleters. Both the backup name and rollback are create-only.
DWORD RenameExport(HANDLE file, const std::wstring &destination)
{
	if (destination.size() > 32767)
		return ERROR_FILENAME_EXCED_RANGE;
	const auto nameBytes = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
	std::vector<unsigned char> storage(sizeof(FILE_RENAME_INFO) + nameBytes, 0);
	const auto rename = reinterpret_cast<FILE_RENAME_INFO *>(storage.data());
	rename->FileNameLength = nameBytes;
	memcpy(rename->FileName, destination.data(), nameBytes);
	return SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())) ?
		ERROR_SUCCESS : GetLastError();
}

DWORD MoveExportAside(HANDLE old, const std::wstring &path, std::wstring &backup)
{
	static std::atomic<uint64_t> sequence{};
	for (unsigned attempt = 0; attempt < 32; ++attempt) {
		backup = path + L".previous." + std::to_wstring(GetCurrentProcessId()) + L"." +
			std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
		const auto error = RenameExport(old, backup);
		if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
			return error;
	}
	return ERROR_ALREADY_EXISTS;
}

DWORD DiscardOwnedExport(HANDLE file)
{
	FILE_DISPOSITION_INFO disposition{TRUE};
	return SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) ?
		ERROR_SUCCESS : GetLastError();
}

DWORD PublishWithBackup(HANDLE old, const std::wstring &path, const std::wstring &backup, migoto::StagedFile &staged)
{
	const auto published = staged.PublishNew(path);
	// If another writer acquired the name, rollback also refuses to replace
	// it. The complete old export remains accessible at the logged backup.
	const auto finished = published ? RenameExport(old, path) : DiscardOwnedExport(old);
	if (finished)
		DX12_LOG("DX12ShaderRegex", "candidate_previous_retained=%S,error=%lu", backup.c_str(), finished);
	return published ? published : finished;
}

void AppendText(std::string &out, std::wstring_view text)
{
	const uint64_t size = text.size() * sizeof(wchar_t);
	out.append(reinterpret_cast<const char *>(&size), sizeof(size));
	out.append(reinterpret_cast<const char *>(text.data()), static_cast<size_t>(size));
}

std::optional<DX12CacheDigest> ToolchainDigest(std::string_view renderer)
{
	if (renderer.empty() || !DX12DxilToolFactory(true))
		return {};
	// Fingerprint the version resources mapped from the actual DLLs used by F9,
	// assembly and signing. The external signer does not expose IDxcVersionInfo2.
	static const auto digest = [renderer]() -> std::optional<DX12CacheDigest> {
		const int regexVersionSize = pcre2_config(PCRE2_CONFIG_VERSION, nullptr);
		if (regexVersionSize <= 0)
			return {};
		std::string versions(static_cast<size_t>(regexVersionSize), '\0');
		if (pcre2_config(PCRE2_CONFIG_VERSION, versions.data()) != regexVersionSize)
			return {};
		versions.append(renderer);
		for (const auto signer : {false, true}) {
			const auto factory = DX12DxilToolFactory(signer);
			HMODULE module = nullptr;
			if (!factory || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(factory), &module))
				return {};
			const auto resource = FindResourceW(module, MAKEINTRESOURCEW(VS_VERSION_INFO), RT_VERSION);
			const auto length = resource ? SizeofResource(module, resource) : 0;
			const auto *data = resource ? static_cast<const char *>(LockResource(LoadResource(module, resource))) : nullptr;
			if (!length || !data)
				return {};
			versions.append(reinterpret_cast<const char *>(&length), sizeof(length));
			versions.append(data, length);
		}
		return Digest(versions.data(), versions.size());
	}();
	return digest;
}

uint32_t HashText(uint32_t seed, std::wstring_view text)
{
	const uint64_t size = text.size() * sizeof(wchar_t);
	return Append(Append(seed, &size, sizeof(size)), text.data(), size);
}

uint32_t Checksum(uint64_t hash, const char *stage, const Header &header,
	const DX12ShaderRegexCacheKey &key, std::span<const uint32_t> groups,
	std::span<const uint32_t> gameGroups, std::span<const unsigned char> bytes)
{
	uint32_t sum = Append(0, &hash, sizeof(hash));
	sum = Append(sum, stage, strlen(stage));
	sum = Append(sum, &header, sizeof(header));
	sum = Append(sum, groups.data(), groups.size_bytes());
	if (key.version == dxilPatchFormatVersion) {
		const uint32_t count = static_cast<uint32_t>(gameGroups.size());
		sum = Append(sum, key.patch.data(), sizeof(key.patch));
		sum = Append(sum, &count, sizeof(count));
	}
	sum = Append(sum, gameGroups.data(), gameGroups.size_bytes());
	return Append(sum, bytes.data(), bytes.size());
}
}

std::shared_ptr<const DX12ShaderRegexCache> DX12ShaderRegexCache::FromIni(const Bunny::IniDocument &ini,
	bool writeEnabled, bool assembleSignatureComments, DX12DxbcDisassemblyOptions dxbc, bool exportFixed)
{
	std::wstring value;
	if (!ini.GetString(L"Rendering", L"cache_directory", &value))
		return {};
	auto path = migoto::ResolveShaderDirectory(DX12RuntimeState::GetModule(), value);
	if (path.empty())
		return {};
	std::error_code error;
	std::filesystem::create_directories(path, error);
	if (error) {
		DX12_LOG("DX12ShaderRegex", "cache_directory_unavailable=%S", path.c_str());
		return {};
	}
	auto cache = std::make_shared<DX12ShaderRegexCache>();
	cache->directory = std::move(path);
	cache->writable = writeEnabled;
	cache->exportFixed = exportFixed;
	auto key = Append(0, &assembleSignatureComments, sizeof(assembleSignatureComments));
	std::string serialized(1, static_cast<char>(assembleSignatureComments));
	std::wstring iniParamsVal;
	if (ini.GetString(L"Rendering", L"ini_params", &iniParamsVal) && !iniParamsVal.empty()) {
		key = HashText(key, iniParamsVal);
		AppendText(serialized, iniParamsVal);
	}
	for (const auto &section : ini.Sections()) {
		if (_wcsnicmp(section.name.c_str(), L"ShaderRegex", 11))
			continue;
		key = HashText(key, section.name);
		AppendText(serialized, section.name);
		AppendText(serialized, section.iniNamespace);
		// Enabling an SM6 declaration or temps group can shift group IDs even for DXBC.
		if (Bunny::IniDocumentText::ToLower(section.name).ends_with(L".insertdeclarations")) {
			constexpr std::wstring_view revision = L"DXIL declare 7";
			key = HashText(key, revision);
			AppendText(serialized, revision);
		}
		const uint64_t count = section.entries.size();
		key = Append(key, &count, sizeof(count));
		serialized.append(reinterpret_cast<const char *>(&count), sizeof(count));
		for (const auto &entry : section.entries) {
			if (entry.hasEquals && !_wcsicmp(entry.key.c_str(), L"temps"))
				key = HashText(key, L"DXIL SSA temps 1");
			key = HashText(key, entry.rawLine);
			AppendText(serialized, entry.rawLine);
			AppendText(serialized, entry.iniNamespace);
		}
	}
	cache->rules = key;
	const uint8_t flags = (dxbc.patchCbOffsets ? 1u : 0u) | (dxbc.showCustomData ? 2u : 0u);
	cache->dxbcRules = flags ? Append(key, &flags, sizeof(flags)) : key;
	cache->rulesDigest = Digest(serialized.data(), serialized.size());
	return cache;
}

std::optional<DX12ShaderRegexCacheKey> DX12ShaderRegexCache::Key(std::string_view renderer,
	std::span<const unsigned char> original) const
{
	DX12ShaderRegexCacheKey key{renderer.empty() ? dxbcFormatVersion : dxilFormatVersion,
		renderer.empty() ? dxbcRules : Append(rules, renderer.data(), renderer.size())};
	if (original.empty())
		return key;
	const auto toolchain = ToolchainDigest(renderer);
	const auto input = Digest(original.data(), original.size());
	if (!rulesDigest || !toolchain || !input)
		return {};
	key.version = dxilPatchFormatVersion;
	key.patch = {*input, *rulesDigest, *toolchain};
	return key;
}

std::filesystem::path DX12ShaderRegexCache::Path(uint64_t hash, const char *stage) const
{
	wchar_t name[64];
	swprintf_s(name, L"%016llx-%hs_dx12_regex.dat", hash, stage);
	return directory / name;
}

void DX12ShaderRegexCache::ExportCandidate(uint64_t hash, const char *stage, uint64_t generation,
	std::wstring_view groups, std::string_view listing, bool dxil) const
{
	if (!exportFixed)
		return;
	wchar_t filename[64];
	swprintf_s(filename, L"%016llx-%hs_regex.txt", hash, stage);
	const auto path = (directory / filename).native();
	migoto::StagedFile staged;
	if (!groups.empty()) {
		const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, groups.data(),
			static_cast<int>(groups.size()), nullptr, 0, nullptr, nullptr);
		if (!size)
			return;
		std::string text = dxil ? ";" : "//";
		const auto offset = text.size();
		text.resize(offset + size);
		if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, groups.data(),
			static_cast<int>(groups.size()), text.data() + offset, size, nullptr, nullptr))
			return;
		text.push_back('\n');
		text.append(listing);
		const auto digest = Digest(text.data(), text.size());
		if (!digest)
			return;
		text.append(ExportFooter(*digest, dxil));
		FILE *file = nullptr;
		if (staged.Open(&file, path, _wfopen_s, L"wbx")) {
			DX12_LOG("DX12ShaderRegex", "candidate_open_failed=%S", path.c_str());
			return;
		}
		const bool written = fwrite(text.data(), 1, text.size(), file) == text.size();
		if (fclose(file) || !written) {
			DX12_LOG("DX12ShaderRegex", "candidate_write_failed=%S", path.c_str());
			return;
		}
	}
	// Serialize cold workers for this cache. Keep verification and bulk writes
	// outside gModLock. Only the final name change must be atomic with F10.
	static std::mutex publishMutex;
	const std::lock_guard lock(publishMutex);
	const auto old = CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (old == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND) {
		DX12_LOG("DX12ShaderRegex", "candidate_target_unavailable=%S", path.c_str());
		return;
	}
	if (old != INVALID_HANDLE_VALUE && !IsOwnedExport(old, dxil)) {
		CloseHandle(old);
		DX12_LOG("DX12ShaderRegex", "candidate_preserved=%S", path.c_str());
		return;
	}
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const bool current = generation == gReloadGeneration;
	DWORD error = ERROR_SUCCESS;
	if (current) {
		if (old == INVALID_HANDLE_VALUE) {
			if (!groups.empty())
				error = staged.PublishNew(path);
		} else if (groups.empty())
			error = DiscardOwnedExport(old);
		else {
			std::wstring backup;
			error = MoveExportAside(old, path, backup);
			if (!error)
				error = PublishWithBackup(old, path, backup, staged);
		}
	}
	if (old != INVALID_HANDLE_VALUE)
		CloseHandle(old);
	ReleaseSRWLockShared(&gModLock);
	if (error)
		DX12_LOG("DX12ShaderRegex", "candidate_publish_failed=%S,error=%lu", path.c_str(), error);
}

bool DX12ShaderRegexCache::Read(uint64_t hash, const char *stage, const DX12ShaderRegexCacheKey &key,
	std::span<const uint32_t> eligible, std::span<const uint32_t> gameEligible, DX12ShaderRegexDiskResult &result) const
{
	std::ifstream file(Path(hash, stage), std::ios::binary | std::ios::ate);
	const std::streamoff length = file.tellg();
	if (length < static_cast<std::streamoff>(sizeof(Header) + sizeof(uint32_t)))
		return false;
	Header header{};
	file.seekg(0);
	if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)) || !header.Matches(key.version, key.rules) ||
		header.patched > 1 || (key.version == dxilFormatVersion && header.patched) || header.num_matches > eligible.size())
		return false;
	auto prefix = header.MetadataSize() + sizeof(uint32_t);
	if (static_cast<uint64_t>(length) < prefix)
		return false;
	const auto readIds = [&](auto &ids, auto candidates) {
		return ids.empty() || (file.read(reinterpret_cast<char *>(ids.data()), ids.size() * sizeof(uint32_t)) &&
			std::is_sorted(ids.begin(), ids.end()) && std::includes(candidates.begin(), candidates.end(), ids.begin(), ids.end()));
	};
	const bool dxilPatchRecord = key.version == dxilPatchFormatVersion;
	std::vector<uint32_t> ids(header.num_matches);
	if (!readIds(ids, dxilPatchRecord && !header.patched ? gameEligible : eligible) ||
		(dxilPatchRecord && header.patched && std::includes(gameEligible.begin(), gameEligible.end(), ids.begin(), ids.end())))
		return false;
	uint32_t gameCount = 0;
	if (dxilPatchRecord) {
		decltype(key.patch) storedKey;
		if (!file.read(reinterpret_cast<char *>(storedKey.data()), sizeof(storedKey)) || storedKey != key.patch ||
			!file.read(reinterpret_cast<char *>(&gameCount), sizeof(gameCount)) || gameCount > gameEligible.size() ||
			(gameCount && !header.patched))
			return false;
		prefix += sizeof(storedKey) + sizeof(gameCount) + uint64_t(gameCount) * sizeof(uint32_t);
	}
	if (static_cast<uint64_t>(length) < prefix)
		return false;
	const auto size = static_cast<uint64_t>(length) - prefix;
	if (size > maxCachedBytecode || (size != 0) != bool(header.patched) || (size && !header.num_matches))
		return false;
	std::vector<uint32_t> gameIds(gameCount);
	if (!readIds(gameIds, gameEligible))
		return false;
	std::vector<unsigned char> bytes(static_cast<size_t>(size));
	if (size && !file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
		return false;
	uint32_t stored;
	if (!file.read(reinterpret_cast<char *>(&stored), sizeof(stored)) || stored != Checksum(hash, stage, header, key, ids, gameIds, bytes))
		return false;
	if (!bytes.empty()) {
		std::string model;
		if (!dx12_shader_parse::GetShaderModelFromBytes(bytes.data(), bytes.size(), &model) || !model.starts_with(stage))
			return false;
	}
	result = {std::move(ids), std::move(gameIds), std::move(bytes)};
	return true;
}

void DX12ShaderRegexCache::Store(uint64_t hash, const char *stage, const DX12ShaderRegexCacheKey &key,
	std::span<const uint32_t> matched, std::span<const uint32_t> gameGroups,
	std::span<const unsigned char> bytes, uint64_t generation) const
{
	if (!writable || matched.size() > UINT32_MAX || gameGroups.size() > UINT32_MAX || bytes.size() > maxCachedBytecode)
		return;
	const auto path = Path(hash, stage).native();
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, path, _wfopen_s, L"wbx"))
		return;
	const Header header{key.version, key.rules, !bytes.empty(), static_cast<uint32_t>(matched.size())};
	const auto sum = Checksum(hash, stage, header, key, matched, gameGroups, bytes);
	const uint32_t gameCount = static_cast<uint32_t>(gameGroups.size());
	const bool written = fwrite(&header, sizeof(header), 1, file) == 1 &&
		(matched.empty() || fwrite(matched.data(), sizeof(uint32_t), matched.size(), file) == matched.size()) &&
		(key.version != dxilPatchFormatVersion || (fwrite(key.patch.data(), sizeof(key.patch), 1, file) == 1 &&
			fwrite(&gameCount, sizeof(gameCount), 1, file) == 1)) &&
		(gameGroups.empty() || fwrite(gameGroups.data(), sizeof(uint32_t), gameGroups.size(), file) == gameGroups.size()) &&
		(bytes.empty() || fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size()) &&
		fwrite(&sum, sizeof(sum), 1, file) == 1;
	if (fclose(file) || !written)
		return;
	// A cold worker from before F10 must not replace the new generation's file.
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (generation == gReloadGeneration)
		staged.Replace(path);
	ReleaseSRWLockShared(&gModLock);
}

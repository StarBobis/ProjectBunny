#include "DX12ModRuntimeInternal.h"
#include "DX12ShaderRegexCache.h"
#include "ShaderDirectory.h"
#include "ShaderRegexCache.h"
#include "StagedFile.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "crc32c.h"

namespace {
using Header = migoto::ShaderRegexCacheHeader;
// Bump when matching, disassembly or assembly semantics change. A single
// atomic record holds the group's IDs, optional DXBC, and their checksum.
constexpr uint32_t dxbcFormatVersion = 1;
constexpr uint32_t dxilFormatVersion = 2;
constexpr uint64_t maxCachedBytecode = 128ull << 20;

uint32_t Append(uint32_t seed, const void *data, size_t bytes)
{
	return bytes ? crc32c_append(seed, static_cast<const uint8_t *>(data), bytes) : seed;
}

uint32_t HashText(uint32_t seed, const std::wstring &text)
{
	const uint64_t size = text.size() * sizeof(wchar_t);
	return Append(Append(seed, &size, sizeof(size)), text.data(), size);
}

uint32_t Checksum(uint64_t hash, const char *stage, const Header &header,
	std::span<const uint32_t> groups, std::span<const unsigned char> bytes)
{
	uint32_t sum = Append(0, &hash, sizeof(hash));
	sum = Append(sum, stage, strlen(stage));
	sum = Append(sum, &header, sizeof(header));
	sum = Append(sum, groups.data(), groups.size_bytes());
	return Append(sum, bytes.data(), bytes.size());
}
}

std::shared_ptr<const DX12ShaderRegexCache> DX12ShaderRegexCache::FromIni(const Bunny::IniDocument &ini,
	bool writeEnabled, bool assembleSignatureComments)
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
	auto key = Append(0, &assembleSignatureComments, sizeof(assembleSignatureComments));
	for (const auto &section : ini.Sections()) {
		if (_wcsnicmp(section.name.c_str(), L"ShaderRegex", 11))
			continue;
		key = HashText(key, section.name);
		const uint64_t count = section.entries.size();
		key = Append(key, &count, sizeof(count));
		for (const auto &entry : section.entries)
			key = HashText(key, entry.rawLine);
	}
	cache->rules = key;
	return cache;
}

std::filesystem::path DX12ShaderRegexCache::Path(uint64_t hash, const char *stage) const
{
	wchar_t name[64];
	swprintf_s(name, L"%016llx-%hs_dx12_regex.dat", hash, stage);
	return directory / name;
}

bool DX12ShaderRegexCache::Read(uint64_t hash, const char *stage, std::span<const uint32_t> eligible,
	std::vector<uint32_t> &matched, std::vector<unsigned char> &bytecode, std::string_view dxilRenderer) const
{
	std::ifstream file(Path(hash, stage), std::ios::binary | std::ios::ate);
	const std::streamoff length = file.tellg();
	if (length < static_cast<std::streamoff>(sizeof(Header) + sizeof(uint32_t)))
		return false;
	Header header{};
	file.seekg(0);
	const bool dxil = !dxilRenderer.empty();
	const auto key = Append(rules, dxilRenderer.data(), dxilRenderer.size());
	const auto version = dxil ? dxilFormatVersion : dxbcFormatVersion;
	if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)) || !header.Matches(version, key) ||
		header.patched > 1 || (dxil && header.patched) || header.num_matches > eligible.size())
		return false;
	const auto prefix = header.MetadataSize() + sizeof(uint32_t);
	if (static_cast<uint64_t>(length) < prefix)
		return false;
	const auto size = static_cast<uint64_t>(length) - prefix;
	if (size > maxCachedBytecode || (size != 0) != bool(header.patched) || (size && !header.num_matches))
		return false;
	std::vector<uint32_t> ids(header.num_matches);
	if (!ids.empty() && (!file.read(reinterpret_cast<char *>(ids.data()), ids.size() * sizeof(uint32_t)) ||
		!std::is_sorted(ids.begin(), ids.end()) || !std::includes(eligible.begin(), eligible.end(), ids.begin(), ids.end())))
		return false;
	std::vector<unsigned char> bytes(static_cast<size_t>(size));
	if (size && !file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
		return false;
	uint32_t stored;
	if (!file.read(reinterpret_cast<char *>(&stored), sizeof(stored)) || stored != Checksum(hash, stage, header, ids, bytes))
		return false;
	if (!bytes.empty()) {
		std::string model;
		if (!dx12_shader_parse::GetShaderModelFromBytes(bytes.data(), bytes.size(), &model) || !model.starts_with(stage))
			return false;
	}
	matched = std::move(ids);
	bytecode = std::move(bytes);
	DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,disk_hit=%s", stage, hash,
		header.patched ? "patch" : (matched.empty() ? "miss" : "match"));
	return true;
}

void DX12ShaderRegexCache::Store(uint64_t hash, const char *stage, std::span<const uint32_t> matched,
	std::span<const unsigned char> bytes, uint64_t generation, std::string_view dxilRenderer) const
{
	if (!writable || matched.size() > UINT32_MAX || bytes.size() > maxCachedBytecode)
		return;
	const auto path = Path(hash, stage).native();
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, path, _wfopen_s, L"wbx"))
		return;
	const auto key = Append(rules, dxilRenderer.data(), dxilRenderer.size());
	const auto version = dxilRenderer.empty() ? dxbcFormatVersion : dxilFormatVersion;
	const Header header{version, key, !bytes.empty(), static_cast<uint32_t>(matched.size())};
	const auto sum = Checksum(hash, stage, header, matched, bytes);
	const bool written = fwrite(&header, sizeof(header), 1, file) == 1 &&
		(matched.empty() || fwrite(matched.data(), sizeof(uint32_t), matched.size(), file) == matched.size()) &&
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

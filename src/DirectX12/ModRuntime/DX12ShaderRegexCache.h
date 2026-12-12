#pragma once
#include "ShaderTools/DX12DxbcDisassembly.h"

#include <cstdint>
#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Bunny { class IniDocument; }

using DX12CacheDigest = std::array<unsigned char, 32>;

struct DX12ShaderRegexCacheKey {
	std::uint32_t version;
	std::uint32_t rules;
	// Only v3 stores full digests of the source, configured rules and loaded DXC pair.
	std::array<DX12CacheDigest, 3> patch{};
};

struct DX12ShaderRegexDiskResult {
	std::vector<std::uint32_t> groups, gameGroups;
	std::vector<unsigned char> bytecode;
};

class DX12ShaderRegexCache
{
public:
	static std::shared_ptr<const DX12ShaderRegexCache> FromIni(const Bunny::IniDocument &ini,
		bool writeEnabled, bool assembleSignatureComments, DX12DxbcDisassemblyOptions dxbc = {}, bool exportFixed = false);

	bool ExportsFixed() const { return exportFixed; }
	void ExportCandidate(std::uint64_t hash, const char *stage, std::uint64_t generation,
		std::wstring_view groups = {}, std::string_view listing = {}, bool dxil = false) const;

	std::optional<DX12ShaderRegexCacheKey> Key(std::string_view renderer,
		std::span<const unsigned char> original = {}) const;
	bool Read(std::uint64_t hash, const char *stage, const DX12ShaderRegexCacheKey &key,
		std::span<const std::uint32_t> eligible, std::span<const std::uint32_t> gameEligible,
		DX12ShaderRegexDiskResult &result) const;
	void Store(std::uint64_t hash, const char *stage, const DX12ShaderRegexCacheKey &key,
		std::span<const std::uint32_t> matched, std::span<const std::uint32_t> gameGroups,
		std::span<const unsigned char> bytecode, std::uint64_t generation) const;

private:
	std::filesystem::path Path(std::uint64_t hash, const char *stage) const;
	std::filesystem::path directory;
	std::uint32_t rules = 0;
	std::uint32_t dxbcRules = 0;
	std::optional<DX12CacheDigest> rulesDigest;
	bool writable = false;
	bool exportFixed = false;
};

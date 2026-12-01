#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace Bunny { class IniDocument; }

class DX12ShaderRegexCache
{
public:
	static std::shared_ptr<const DX12ShaderRegexCache> FromIni(const Bunny::IniDocument &ini,
		bool writeEnabled, bool assembleSignatureComments);

	bool Read(std::uint64_t hash, const char *stage, std::span<const std::uint32_t> eligible,
		std::vector<std::uint32_t> &matched, std::vector<unsigned char> &bytecode, std::string_view dxilRenderer) const;
	void Store(std::uint64_t hash, const char *stage, std::span<const std::uint32_t> matched,
		std::span<const unsigned char> bytecode, std::uint64_t generation, std::string_view dxilRenderer) const;

private:
	std::filesystem::path Path(std::uint64_t hash, const char *stage) const;
	std::filesystem::path directory;
	std::uint32_t rules = 0;
	bool writable = false;
};

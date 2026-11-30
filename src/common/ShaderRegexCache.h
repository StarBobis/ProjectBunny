#pragma once

#include <cstdint>

namespace migoto {

// The ordered group IDs immediately follow this header in both backends.
struct ShaderRegexCacheHeader
{
	std::uint32_t version;
	std::uint32_t shader_regex_hash;
	std::uint32_t patched;
	std::uint32_t num_matches;

	bool Matches(std::uint32_t format, std::uint32_t rules) const noexcept
	{
		return version == format && shader_regex_hash == rules;
	}

	std::uint64_t MetadataSize() const noexcept
	{
		return sizeof(*this) + std::uint64_t(num_matches) * sizeof(std::uint32_t);
	}
};
static_assert(sizeof(ShaderRegexCacheHeader) == 16);

} // namespace migoto

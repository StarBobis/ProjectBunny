#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dxgiformat.h>
#include <limits>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace migoto {

enum class ResourceDataWarning { InvalidToken, NormalizedNaN, SignedRange, UnsignedRange };

template<class Char>
bool IsQuotedResourceData(const std::basic_string<Char> &setting)
{
	return setting.size() >= 2 && setting.front() == '"' && setting.back() == '"';
}

// DX11 stores one low byte per UTF-16 code unit, with no escapes or terminating NUL.
// The caller resolves an omitted format to R8_UINT before decoding.
template<class Char>
bool ParseQuotedResourceData(const std::basic_string<Char> &setting, DXGI_FORMAT format,
	std::vector<unsigned char> &bytes)
{
	if (!IsQuotedResourceData(setting) || (format != DXGI_FORMAT_R8_UINT && format != DXGI_FORMAT_R8_SINT))
		return false;
	bytes.resize(setting.size() - 2);
	std::transform(setting.begin() + 1, setting.end() - 1, bytes.begin(),
		[](Char ch) { return static_cast<unsigned char>(ch); });
	return true;
}

namespace resource_data {

inline const char *ScanFormat(float) { return "%f%n"; }
inline const char *ScanFormat(unsigned int) { return "%u%n"; }
inline const char *ScanFormat(int) { return "%i%n"; }
inline const char *ScanFormat(unsigned short) { return "%hu%n"; }
inline const char *ScanFormat(short) { return "%hi%n"; }
inline const char *ScanFormat(unsigned char) { return "%hhu%n"; }
inline const char *ScanFormat(signed char) { return "%hhi%n"; }

template<class Stored, bool normalized = false, class Warn>
void ReadComponents(std::istringstream &tokens, std::vector<unsigned char> &bytes, Warn &warn)
{
	using Input = std::conditional_t<normalized, float, Stored>;
	static_assert(sizeof(Input) <= sizeof(unsigned int));
	std::string token;
	while (std::getline(tokens, token, ' ')) {
		if (token.empty())
			continue;
		int end = 0;
		unsigned bits = 0;
		Input value{};
		if (sscanf_s(token.c_str(), "0x%x%n", &bits, &end) == 1 && static_cast<size_t>(end) == token.size()) {
			// Windows is little-endian. Hex literals supply the low bits of the input type.
			std::memcpy(&value, &bits, sizeof(value));
		} else if (sscanf_s(token.c_str(), ScanFormat(value), &value, &end) != 1 || static_cast<size_t>(end) != token.size()) {
			warn(ResourceDataWarning::InvalidToken, token, 0.0f);
			continue;
		}

		Stored encoded;
		if constexpr (normalized) {
			constexpr float low = std::is_signed_v<Stored> ? -1.0f : 0.0f;
			if (std::isnan(value)) {
				warn(ResourceDataWarning::NormalizedNaN, token, value);
				value = 0;
			} else if (value < low || value > 1.0f) {
				warn(std::is_signed_v<Stored> ? ResourceDataWarning::SignedRange : ResourceDataWarning::UnsignedRange, token, value);
				value = (std::clamp)(value, low, 1.0f);
			}
			encoded = static_cast<Stored>(value * (std::numeric_limits<Stored>::max)());
		} else {
			encoded = value;
		}
		const auto *first = reinterpret_cast<const unsigned char *>(&encoded);
		bytes.insert(bytes.end(), first, first + sizeof(encoded));
	}
}

} // namespace resource_data

// A format describes the encoding of each supplied scalar, even for vector formats.
// It does not change the format/stride of the resource or pad an incomplete vector.
template<class Warn>
bool ParseNumericResourceData(DXGI_FORMAT format, std::istringstream &tokens,
	std::vector<unsigned char> &bytes, Warn warn)
{
	using resource_data::ReadComponents;
	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		ReadComponents<float>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32_UINT:
		ReadComponents<unsigned int>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R32G32B32_SINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R32_SINT:
		ReadComponents<int>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		ReadComponents<unsigned short, true>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16_SNORM:
		ReadComponents<short, true>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16_UINT:
		ReadComponents<unsigned short>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R16_SINT:
		ReadComponents<short>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_A8_UNORM:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		ReadComponents<unsigned char, true>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8_SNORM:
		ReadComponents<signed char, true>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R8_UINT:
		ReadComponents<unsigned char>(tokens, bytes, warn);
		break;
	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R8_SINT:
		ReadComponents<signed char>(tokens, bytes, warn);
		break;
	default:
		return false;
	}
	return true;
}

} // namespace migoto

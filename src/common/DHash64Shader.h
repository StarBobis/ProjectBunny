#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace migoto {

inline constexpr std::string_view kDHash64ComputeShaderHlsl = R"(
Texture2D<float4> Source : register(t0);
SamplerState LinearClamp : register(s0);
RWStructuredBuffer<uint> Bits : register(u0);

// 9 samples per row, 8 rows.
groupshared float SampleValue[72];

// One bit per comparison.
groupshared uint HashBits[64];

// Equal contribution from all four channels.
static const float4 ChannelWeights = float4(0.25f, 0.25f, 0.25f, 0.25f);

// Encode a value from 0..16 into a 16-bit thermometer code.
uint Thermometer16(uint value)
{
    return (1u << value) - 1u;
}

[numthreads(64, 1, 1)]
void main(uint3 GroupThreadID : SV_GroupThreadID)
{
    uint i = GroupThreadID.x;

    uint x = i & 7u;
    uint y = i >> 3u;

    // Sample the left position for each comparison.
    float2 uv = float2(((float)x + 0.5f) / 9.0f, ((float)y + 0.5f) / 8.0f);

    float4 color = Source.SampleLevel(LinearClamp, uv, 0);
    SampleValue[i + y] = dot(color, ChannelWeights);

    // Sample the rightmost column. The other right-hand samples
    // are already covered by the next thread's left-hand sample.
    if (i < 8u)
    {
        float2 uv_last = float2(8.5f / 9.0f, ((float)i + 0.5f) / 8.0f);

        float4 last = Source.SampleLevel(LinearClamp, uv_last, 0);
        SampleValue[i * 9u + 8u] = dot(last, ChannelWeights);
    }

    // All 72 samples must be available before comparison.
    GroupMemoryBarrierWithGroupSync();

    // Calculate one dHash bit per thread.
    uint sample_index = i + y;

    HashBits[i] = SampleValue[sample_index] > SampleValue[sample_index + 1u] ? 1u : 0u;

    // All 64 comparison bits must be available before packing.
    GroupMemoryBarrierWithGroupSync();

    // Pack the hash into two 32-bit words.
    if (i == 0u)
    {
        uint hash_low = 0u;
        uint hash_high = 0u;

        [unroll]
        for (uint b = 0u; b < 32u; ++b)
        {
            hash_low |= HashBits[b] << b;
            hash_high |= HashBits[b + 32u] << b;
        }

        // Zero dHash fallback: encode RGBA using thermometer codes.
        if ((hash_low | hash_high) == 0u)
        {
            float4 center = Source.SampleLevel(LinearClamp, float2(0.5f, 0.5f), 0);

            // Quantize each channel to 17 levels (0..16).
            // Explicit floor(+0.5) matches Python's half-up rounding.
            uint4 q = (uint4)floor(saturate(center) * 16.0f + 0.5f);

            // Generate 16-bit thermometer codes.
            uint r = Thermometer16(q.r);
            uint g = Thermometer16(q.g);
            uint b = Thermometer16(q.b);
            uint a = Thermometer16(q.a);

            // Pack four 16-bit channels into 64 bits.
            // Bits[0] = lower 32 bits (B, A)
            // Bits[1] = upper 32 bits (R, G)
            hash_low = (b << 16u) | a;
            hash_high = (r << 16u) | g;
        }

        // Output layout:
        // Bits[0] = hash bits  0..31
        // Bits[1] = hash bits 32..63
        Bits[0] = hash_low;
        Bits[1] = hash_high;
    }
}
)";

struct DHashSnapshotLayout {
    std::uint64_t width = 1;
    std::uint32_t height = 1;
    std::uint32_t sampleMip = 0;
    std::uint32_t mipLevels = 1;
};

// BC top levels must have block-aligned dimensions, although their lower mips
// may be smaller than a 4x4 block. Preserve the selected mip dimensions by
// placing it below an aligned private top level rather than padding the sampled
// image and shifting normalized sampling coordinates.
inline constexpr DHashSnapshotLayout ComputeDHashSnapshotLayout(
    std::uint64_t textureWidth,
    std::uint32_t textureHeight,
    std::uint32_t mipLevel,
    bool isBlockCompressed) noexcept
{
    DHashSnapshotLayout layout{};
    layout.width = mipLevel < 64u
        ? (std::max)(std::uint64_t{1}, textureWidth >> mipLevel)
        : std::uint64_t{1};
    layout.height = mipLevel < 32u
        ? (std::max)(std::uint32_t{1}, textureHeight >> mipLevel)
        : std::uint32_t{1};
    if (isBlockCompressed) {
        while ((layout.width % 4u) != 0u || (layout.height % 4u) != 0u) {
            layout.width *= 2u;
            layout.height *= 2u;
            ++layout.sampleMip;
        }
    }
    layout.mipLevels = layout.sampleMip + 1u;
    return layout;
}

inline constexpr std::uint64_t PackDHashWords(
    std::uint32_t lowWord,
    std::uint32_t highWord) noexcept
{
    return static_cast<std::uint64_t>(lowWord) |
        (static_cast<std::uint64_t>(highWord) << 32);
}

} // namespace migoto

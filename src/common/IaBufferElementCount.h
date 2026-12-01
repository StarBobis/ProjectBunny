#pragma once

#include <cstdint>
#include "DxgiFormatSize.h"

namespace migoto {

// A named buffer reference inherits its declared stride, typed format size, or full byte width.
constexpr std::uint32_t BufferBindingStride(std::uint32_t stride, DXGI_FORMAT format, std::uint32_t bytes)
{
    if (stride)
        return stride;
    const auto typed = DxgiFormatSize(format);
    return typed ? typed : bytes;
}

// DX11 calculates draw-relative IA offsets in unsigned 32-bit arithmetic.
constexpr std::uint32_t VertexRegionOffset(std::uint32_t bytes, std::uint32_t first, std::uint32_t stride)
{
    return bytes + first * stride;
}

constexpr std::uint32_t IndexRegionOffset(std::uint32_t bytes, std::uint32_t first, DXGI_FORMAT format)
{
    return bytes + first * (format == DXGI_FORMAT_R32_UINT ? 4u : 2u);
}

constexpr std::uint32_t BufferElementCount(std::uint32_t bytes, std::uint32_t offset, std::uint32_t stride)
{
    return stride && offset <= bytes ? (bytes - offset) / stride : 0;
}

constexpr std::uint32_t IndexCount(std::uint32_t bytes, std::uint32_t offset, DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R16_UINT: return BufferElementCount(bytes, offset, 2);
    case DXGI_FORMAT_R32_UINT: return BufferElementCount(bytes, offset, 4);
    default: return 0;
    }
}

} // namespace migoto

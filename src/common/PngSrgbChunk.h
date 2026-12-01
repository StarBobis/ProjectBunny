#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace migoto {
// Read only bounded chunk headers and the intent byte before the first IDAT.
template<class ReadAt>
bool PngHasSrgbChunk(uint64_t file_size, ReadAt readAt) noexcept
{
    if (file_size < 8)
        return false;
    unsigned char signature[8] = {};
    if (!readAt(0, signature, sizeof(signature)) ||
        std::memcmp(signature, "\x89PNG\r\n\x1a\n", sizeof(signature)) != 0)
        return false;

    uint64_t position = sizeof(signature);
    while (file_size - position >= 12) {
        unsigned char header[8] = {};
        if (!readAt(position, header, sizeof(header)))
            return false;
        const uint32_t length = (static_cast<uint32_t>(header[0]) << 24) |
            (static_cast<uint32_t>(header[1]) << 16) |
            (static_cast<uint32_t>(header[2]) << 8) | header[3];
        // PNG lengths are limited to 31 bits. Subtraction before addition also
        // rejects truncated data/CRC and avoids length+4 integer overflow.
        if (length > 0x7fffffffu || length > file_size - position - 12)
            return false;
        if (std::memcmp(header + 4, "sRGB", 4) == 0) {
            unsigned char intent = 0;
            return length == 1 && readAt(position + 8, &intent, 1) && intent <= 3;
        }
        if (std::memcmp(header + 4, "IDAT", 4) == 0 || std::memcmp(header + 4, "IEND", 4) == 0)
            return false;
        position += static_cast<uint64_t>(length) + 12;
    }
    return false;
}

inline bool PngHasSrgbChunk(const unsigned char *bytes, size_t size) noexcept
{
    return PngHasSrgbChunk(size, [bytes](uint64_t offset, unsigned char *out, size_t count) {
        std::memcpy(out, bytes + offset, count);
        return true;
    });
}
}

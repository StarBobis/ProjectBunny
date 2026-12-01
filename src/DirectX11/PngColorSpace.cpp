#include "PngColorSpace.h"

#include <cstdio>
#include "PngSrgbChunk.h"
#include <memory>

bool PngHasSrgbChunk(const std::wstring& filename) noexcept
{
    std::unique_ptr<FILE, decltype(&std::fclose)> file(_wfopen(filename.c_str(), L"rb"), &std::fclose);
    if (!file || _fseeki64(file.get(), 0, SEEK_END) != 0)
        return false;
    const auto end = _ftelli64(file.get());
    return end >= 0 && migoto::PngHasSrgbChunk(static_cast<uint64_t>(end),
        [&](uint64_t offset, unsigned char *out, size_t count) {
            return _fseeki64(file.get(), static_cast<__int64>(offset), SEEK_SET) == 0 &&
                std::fread(out, 1, count, file.get()) == count;
        });
}

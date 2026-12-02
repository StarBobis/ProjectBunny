#pragma once
#include <array>
#include <cstdint>
#include <sstream>
#include <string>

namespace migoto::tests {

// The game R16 IB reads vertices 0..2. The named R32 IB reads vertices 3..5.
inline constexpr std::array<std::uint32_t, 9> optionalIndexPixels{
    0x1602010a, 0x1602010a, 0x0b01010a, 0x1602010a, 0x0b01010a, 0, 0x1602010a, 0x1602010a, 0x1602010a
};
inline std::string OptionalIndexIni(std::uint64_t hash, const std::string &directory = {}, bool firstTriangle = false)
{
    std::ostringstream ini;
    const auto stages = "vs=" + directory + "auto-window-vs.hlsl\nps=" + directory + "auto-window-ps.hlsl\ncull=none\n";
    ini << "global $x=0\n[ShaderOverrideOptionalIndices]\nhash=" << std::hex << hash
        << "\nhandling=skip\nif $x == 8\nrun=CustomShaderOptionalIndexControl\nelse\nrun=CustomShaderOptionalIndex\nendif\n"
        "[CustomShaderOptionalIndexControl]\n" << stages << "ib=ResourceOptionalIndices\ndrawindexed=3,0,0\n"
        "[CustomShaderOptionalIndex]\n" << stages <<
        "if $x == 1 || $x == 3 || $x == 5 || $x == 6 || $x == 7\nib=ResourceOptionalIndices\nendif\n"
        "if $x == 7\npost run=CommandListOptionalIndexPost\nelse\npre run=CommandListOptionalIndex\nendif\n"
        "[CommandListOptionalIndex]\nif $x == 0\nib=ref ResourceOptionalIndices unless_null\nendif\n"
        "if $x == 1\nib=ResourceEmpty unless_null\nib=ResourceEmptyFile unless_null\nendif\n"
        "if $x == 2\nib=unless_null ref ResourceEmpty\nendif\n"
        "if $x == 3\nib=ref ResourceMissingFile unless_null\nendif\n"
        "if $x == 4 || $x == 6\nib=ResourceNeverDeclared unless_null\nendif\n"
        "if $x == 5\nib=null unless_null\nendif\ndrawindexed=3,0,0\n"
        "[CommandListOptionalIndexPost]\npost ib=unless_null ResourceMissingFile\npost drawindexed=3,0,0\n"
        "[ResourceEmpty]\n[ResourceMissingFile]\ntype=Buffer\nformat=R32_UINT\nfilename=" << directory << "no-indices.buf\n"
        "[ResourceEmptyFile]\ntype=Buffer\nformat=R32_UINT\nfilename=" << directory << "empty-optional.ib\n"
        "[ResourceOptionalIndices]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT " << (firstTriangle ? "0 1 2\n" : "3 4 5\n");
    return ini.str();
}
}

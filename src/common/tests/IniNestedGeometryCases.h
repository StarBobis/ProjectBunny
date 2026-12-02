#pragma once

#include <array>
#include <cstdint>
#include <sstream>
#include <string>

namespace migoto::tests {

inline std::string NestedGeometryIni(std::uint64_t pixelHash, bool withAbort, const std::string &directory = {}, bool autoCount = false)
{
    std::ostringstream ini;
    ini << "global $x=0\nglobal $outer=0\nglobal $fresh=0\n[ShaderOverrideNestedGeometry]\nhash="
        << std::hex << pixelHash << "\nhandling=skip\nif $x < 5\nrun=CustomShaderGeometry\nendif\n"
        "if $x >= 5\nrun=CustomShaderGeometryQuota\nendif\npre $outer=$outer+1\npost $fresh=$fresh+1\n";
    const std::string stages = "vs=" + directory + "vertex-colors.hlsl\nps=" + directory + "geometry-colors.hlsl\ncull=none\n";
    ini << "[CustomShaderGeometry]\n" << stages <<
        "post vb0=null\nif $x < 3\nrun=CommandListGeometry\nendif\n"
        "if $x == 3\npost run=CommandListGeometry\nendif\nif $x == 4\npre run=CommandListGeometry\nendif\n"
        "[CustomShaderGeometryQuota]\n" << stages << "max_executions_per_frame=1\npre run=CommandListGeometry\n"
        "[CommandListGeometry]\nib=ResourceGeometryIndices\nrun=CommandListGeometryLeaf\n"
        "[CommandListGeometryLeaf]\nlocal $vertices=3\nvb0=ResourceGeometryRed\nvb31=null\n"
        "if vb0->stride == 4\n" << (autoCount ? "draw=auto" : "drawindexed=$vertices,0,0") << "\nendif\n";
    if (withAbort)
        ini << "if $x == 1\npre handling=abort\nendif\n";
    ini << "post vb31=ref ResourceGeometryColors unless_null\nif vb31->stride == 8\n";
    if (autoCount)
        ini << "if $x == 4 || $x == 5\npost drawindexedinstanced=auto\nelse\npost drawindexed=auto\nendif\n";
    else
        ini << "post drawindexed=$vertices,0,0\n";
    ini << "endif\n";
    if (withAbort)
        ini << "if $x == 2\npost handling=abort\nendif\n";
    ini << "[ResourceGeometryIndices]\ntype=Buffer\nformat=R16_UINT\nfilename=" << directory << "visible.ib\n"
        "[ResourceGeometryRed]\ntype=Buffer\nstride=4\nformat=R8G8B8A8_UNORM\ndata=R32_UINT 255 255 255\n"
        "[ResourceGeometryColors]\ntype=Buffer\nstride=8\nfilename=" << directory << "vertex-colors.buf\n";
    return ini.str();
}

inline constexpr std::array<unsigned, 7> nestedGeometryWithAbort{3, 2, 2, 3, 3, 3, 3};
inline constexpr std::array<unsigned, 7> nestedGeometryWithoutAbort{3, 3, 3, 3, 3, 3, 3};

} // namespace migoto::tests

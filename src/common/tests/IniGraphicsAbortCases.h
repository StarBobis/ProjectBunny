#pragma once

#include <array>
#include <cstdint>
#include <sstream>
#include <string>

namespace migoto::tests {

inline constexpr std::array<const wchar_t *, 8> graphicsAbortCounters{
    L"$tail", L"$explicitpost", L"$a", L"$b", L"$hashpost", L"$regexpost", L"$pspre", L"$pspost"
};
inline constexpr std::array<unsigned, 7> graphicsAbortEffects{0xf0, 0xf0, 0xf0, 0xf3, 0xff, 0xff, 0xcf};

inline std::string GraphicsAbortIni(std::uint64_t vertexHash, unsigned quota, const std::string &shaderDirectory = {})
{
    std::ostringstream ini;
    ini << "global $x=0\nglobal $tail=0\nglobal $explicitpost=0\nglobal $a=0\nglobal $b=0\n"
        "global $hashpost=0\nglobal $regexpost=0\nglobal $pspre=0\nglobal $pspost=0\n"
        "[ShaderOverrideHash]\nhash=" << std::hex << vertexHash << std::dec <<
        "\npre run=CommandListParent\npost run=CommandListPostGate\npost $hashpost=$hashpost+1\n"
        "[CommandListParent]\nif $x == 1 || $x == 2\nhandling=skip\nendif\nrun=CustomShaderStop\n"
        "$tail=$tail+1\npost $explicitpost=$explicitpost+1\n"
        "[CommandListPostGate]\nif $x == 6\npost handling=abort\nendif\n"
        "[CustomShaderStop]\nvs=" << shaderDirectory << "custom-vs.hlsl\nps=" << shaderDirectory << "pre.hlsl\n"
        "cull=none\ndraw=3,0\nif $x <= 1\npre handling=abort\nendif\n"
        "if $x == 2\npost handling=abort\nendif\npost draw=3,0\n"
        "[ShaderRegexA]\nshader_model=vs_5_0\nif $x == 3\npre handling=abort\nendif\n$a=$a+1\n"
        "[ShaderRegexB]\nshader_model=vs_5_0\nrun=CustomShaderQuota\n$b=$b+1\npost $regexpost=$regexpost+1\n"
        "[ShaderRegexPS]\nshader_model=ps_5_0\n$pspre=$pspre+1\npost $pspost=$pspost+1\n"
        "[CustomShaderQuota]\nvs=" << shaderDirectory << "custom-vs.hlsl\nps=" << shaderDirectory << "abort-blue.hlsl\n"
        "cull=none\nmax_executions_per_frame=" << quota << "\ndraw=3,0\n";
    return ini.str();
}

} // namespace migoto::tests

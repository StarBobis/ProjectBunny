#pragma once

#include <array>
#include <cstdint>
#include <sstream>
#include <string>

namespace migoto::tests {

inline constexpr char namedVariableScope[] =
    "namespace=Phase Test.ini\n[Constants]\nglobal $value=10\n"
    "[CommandListLocal]\nlocal $temp=2\npre $temp=$temp+5\npre $value=$value+$temp\npre $trace=$trace*10+2\n"
    "if 1\nlocal $step=4\nif 1\npre $temp=$temp+$step\nendif\nendif\npre $scope_result=$temp\n"
    "pre $retained=$unknown+4\n"
    "if 0\nlocal $if_only=1\nelse\npre $if_only=31\nendif\n"
    "if 0\nlocal $block_only=1\nendif\npre $block_only=32\n"
    "local $\\phase\\invalid=1\npre $\\phase\\invalid=33\n"
    "prep $trace=99\npre pre $trace=98\npre post $trace=97\n"
    "pre $trace=1 +\npre $value=\npre $missing=4\n";

inline constexpr std::array<const wchar_t *, 5> invalidNamedTargets{
    L"$if_only", L"$block_only", L"$\\phase test.ini\\if_only", L"$\\phase test.ini\\block_only", L"$\\phase\\invalid"
};

inline std::string NamedVariablePhaseIni(std::uint64_t hash)
{
    std::ostringstream ini;
    ini << "global $trace=0\nglobal $value=1\nglobal $temp=100\nglobal $observed=0\nglobal locked $fixed=8\n"
        "global $scope_result=0\nglobal $retained=19\n"
        "[ShaderOverrideVariablePhases]\nhash=" << std::hex << hash <<
        "\npre run=CommandListBefore\npost run=CommandListAfter\n"
        "[CommandListBefore]\nrun=CommandList\\Phase Test.ini\\Local\n"
        "pre  $\\Phase Test.ini\\value = $\\Phase Test.ini\\value + 1\npre $fixed=1\n"
        "[CommandListAfter]\npost $observed=$\\Phase Test.ini\\value\npost $trace=$trace*10+3\n";
    return ini.str();
}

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

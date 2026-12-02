#pragma once

#include <array>
#include <cstdint>
#include <sstream>
#include <string>

namespace migoto::tests {

// Native controls draw explicit counts against the same views as the INI.
struct GeometryAutoCase {
    unsigned vertexBytes, verticesOrIndices, callerInstances, callerFirst;
};
inline constexpr std::array<GeometryAutoCase, 9> geometryAutoCases{{
    {2, 0, 2, 5}, {12, 3, 2, 5}, {12, 6, 2, 5}, {24, 0, 2, 5},
    {24, 3, 2, 5}, {24, 3, 1, 5}, {24, 3, 2, 5}, {24, 3, 2, 0}, {24, 0, 2, 5}
}};
inline constexpr char geometryAutoVertexShader[] =
    "struct O{float4 p:SV_Position;nointerpolation float4 data:TEXCOORD0;};"
    "O main(uint v:SV_VertexID,uint n:SV_InstanceID,uint marker:VALUE,uint tag:TAG){O o;"
    "uint k=v%3;o.p=float4(k==1?3:-1,k==2?3:-1,0,1);"
    "o.data=float4(tag,n+1,v/3+1,marker)/255.0;return o;}";
inline constexpr char geometryAutoPixelShader[] =
    "float4 main(float4 p:SV_Position,nointerpolation float4 data:TEXCOORD0):SV_Target{return data;}";

inline std::string GeometryAutoWindowIni(std::uint64_t hash, const std::string &directory = {})
{
    std::ostringstream ini;
    ini << "global $x=0\n[ShaderOverrideAutoWindow]\nhash=" << std::hex << hash
        << "\nhandling=skip\npost run=CustomShaderAutoWindow\n[CustomShaderAutoWindow]\nvs="
        << directory << "auto-window-vs.hlsl\nps=" << directory << "auto-window-ps.hlsl\ncull=none\n"
        "run=CommandListAutoWindow\n[CommandListAutoWindow]\nif $x == 2\nvb0=ResourceAutoWindowVertices\nendif\n"
        "if $x == 3\nvb0=null\nendif\nif $x < 4\ndraw=auto\nendif\n"
        "if $x == 4\ndrawindexed=auto\nendif\nif $x >= 5\nib=ResourceAutoWindowIndices\n"
        "if $x == 8\nib=null\nendif\ndrawindexedinstanced=auto\nendif\n"
        "[ResourceAutoWindowVertices]\ntype=Buffer\nstride=4\nformat=R32_UINT\ndata=R32_UINT 33 33 33 44 44 44\n"
        "[ResourceAutoWindowIndices]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT 3 4 5\n";
    return ini.str();
}

} // namespace migoto::tests

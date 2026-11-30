#pragma once

namespace migoto::tests::shader_regex {
inline constexpr char varyingPixel[] = "float4 main(float4 p:SV_Position,float4 c:COLOR):SV_Target{return c;}";
inline constexpr char constantPixel[] = "float4 main():SV_Target{return float4(0,1,0,1);}";
inline constexpr char varyingPattern[] = R"(^\s*MOV\s+(?<output>o0\.xyzw),)" "\n; ignore comment\n"
	R"(   \s*v[0-9]+\.xyzw)";
inline constexpr char constantPattern[] = R"(^\s*mov\s+o0\.xyzw,\s*l\()";
}

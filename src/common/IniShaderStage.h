#pragma once

namespace Bunny {

enum class CommandListShaderStage
{
	Unknown,
	Vertex,
	Pixel,
	Compute,
	Hull,
	Domain,
	Geometry
};

constexpr CommandListShaderStage ShaderStageFromInitial(wchar_t initial)
{
	using Stage = CommandListShaderStage;
	switch (initial) {
	case L'v': return Stage::Vertex;
	case L'h': return Stage::Hull;
	case L'd': return Stage::Domain;
	case L'g': return Stage::Geometry;
	case L'p': return Stage::Pixel;
	case L'c': return Stage::Compute;
	default: return Stage::Unknown;
	}
}

} // namespace Bunny

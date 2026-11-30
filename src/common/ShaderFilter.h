#pragma once

#include <limits>
#include <string_view>

namespace migoto {

inline constexpr std::wstring_view ShaderFilterStages = L"vhdgpc";
inline constexpr float UnsetShaderFilterIndex = (std::numeric_limits<float>::max)();

inline constexpr size_t ShaderFilterStage(std::wstring_view operand)
{
	return operand.size() == 2 && operand[1] == L's' ? ShaderFilterStages.find(operand[0]) : std::wstring_view::npos;
}

inline void LinkShaderFilterIndex(float &current, float candidate)
{
	if (current == UnsetShaderFilterIndex)
		current = candidate;
}

inline float MatchedShaderFilterValue(float index)
{
	return index == UnsetShaderFilterIndex ? 1.0f : index;
}

} // namespace migoto

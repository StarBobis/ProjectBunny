#pragma once

#include "FrameAnalysisOptions.h"

namespace migoto {
// One-shot resource analysis may span empty presents from frame generation.
// Bound the wait for applications that keep presenting without rendering.
inline constexpr unsigned MaxEmptyAnalysisPresents = 8;

inline constexpr unsigned EmptyAnalysisPresentAllowance(unsigned options)
{
	using O = FrameAnalysisOptions;
	constexpr unsigned drawResources = static_cast<unsigned>(O::DUMP_RT) | static_cast<unsigned>(O::DUMP_DEPTH) |
		static_cast<unsigned>(O::DUMP_SRV) | static_cast<unsigned>(O::DUMP_XB_MASK) | static_cast<unsigned>(O::DUMP_INDIRECT);
	return (options & drawResources) && !(options & static_cast<unsigned>(O::HOLD)) ? MaxEmptyAnalysisPresents : 0;
}
}

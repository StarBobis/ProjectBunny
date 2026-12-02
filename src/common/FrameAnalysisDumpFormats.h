#pragma once

#include "FrameAnalysisOptions.h"

namespace migoto {
inline constexpr unsigned DefaultFrameAnalysisFormats(unsigned options, bool draw, FrameAnalysisOptions textureDefault)
{
	using F = FrameAnalysisOptions;
	if (!(options & static_cast<unsigned>(F::FMT_2D_MASK)))
		options |= static_cast<unsigned>(textureDefault);
	if (!(options & static_cast<unsigned>(F::FMT_BUF_MASK))) {
		if (!draw)
			options |= static_cast<unsigned>(F::FMT_BUF_BIN) | static_cast<unsigned>(F::FMT_BUF_TXT);
		else if (options & static_cast<unsigned>(F::DUMP_XB_MASK))
			options |= static_cast<unsigned>(F::FMT_BUF_TXT);
	}
	return options;
}
}

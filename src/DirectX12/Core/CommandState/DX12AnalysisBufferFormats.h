#pragma once

#include "FrameAnalysisOptions.h"

namespace DX12AnalysisOptions {
constexpr unsigned Bits(FrameAnalysisOptions option) { return static_cast<unsigned>(option); }

constexpr unsigned Rt = Bits(FrameAnalysisOptions::DUMP_RT);
constexpr unsigned Depth = Bits(FrameAnalysisOptions::DUMP_DEPTH);
constexpr unsigned Srv = Bits(FrameAnalysisOptions::DUMP_SRV);
constexpr unsigned Cb = Bits(FrameAnalysisOptions::DUMP_CB);
constexpr unsigned Vb = Bits(FrameAnalysisOptions::DUMP_VB);
constexpr unsigned Ib = Bits(FrameAnalysisOptions::DUMP_IB);
constexpr unsigned All = Rt | Depth | Srv | Cb | Vb | Ib;
constexpr unsigned Persist = Bits(FrameAnalysisOptions::PERSIST);
constexpr unsigned Binary = Bits(FrameAnalysisOptions::FMT_BUF_BIN);
constexpr unsigned Text = Bits(FrameAnalysisOptions::FMT_BUF_TXT);
constexpr unsigned BothFormats = Binary | Text;
constexpr unsigned Supported = All | Persist | BothFormats | Bits(FrameAnalysisOptions::FMT_2D_DDS);
constexpr unsigned DefaultOptions = All | BothFormats;

constexpr unsigned BufferFormats(unsigned options, bool draw)
{
	if (options & BothFormats)
		return options & BothFormats;
	if (!draw)
		return BothFormats;
	return options & (Cb | Vb | Ib) ? Text : 0;
}
} // namespace DX12AnalysisOptions

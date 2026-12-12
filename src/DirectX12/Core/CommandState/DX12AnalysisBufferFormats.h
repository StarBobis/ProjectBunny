#pragma once

#include "FrameAnalysisDumpFormats.h"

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
constexpr unsigned Description = Bits(FrameAnalysisOptions::FMT_DESC);
// Explicit dump commands can encode a named file texture as a JPEG preview.
// Bound resource capture still publishes DDS and keeps its own option mask.
constexpr unsigned NamedTextureFormats = Bits(FrameAnalysisOptions::FMT_2D_MASK) & ~Description;
constexpr unsigned Supported = All | Persist | BothFormats | Description | Bits(FrameAnalysisOptions::FMT_2D_DDS);
constexpr unsigned DefaultOptions = All | BothFormats;

constexpr unsigned BufferFormats(unsigned options)
{
	return migoto::DefaultFrameAnalysisFormats(options, true, FrameAnalysisOptions::FMT_2D_DDS) & BothFormats;
}

constexpr bool TextureDds(unsigned options)
{
	return (migoto::DefaultFrameAnalysisFormats(options, true, FrameAnalysisOptions::FMT_2D_DDS) &
		Bits(FrameAnalysisOptions::FMT_2D_DDS)) != 0;
}
} // namespace DX12AnalysisOptions

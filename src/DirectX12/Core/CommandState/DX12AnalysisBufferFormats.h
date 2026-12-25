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
constexpr unsigned Indirect = Bits(FrameAnalysisOptions::DUMP_INDIRECT);
constexpr unsigned All = Rt | Depth | Srv | Cb | Vb | Ib;
constexpr unsigned Persist = Bits(FrameAnalysisOptions::PERSIST);
constexpr unsigned Binary = Bits(FrameAnalysisOptions::FMT_BUF_BIN);
constexpr unsigned Text = Bits(FrameAnalysisOptions::FMT_BUF_TXT);
constexpr unsigned BothFormats = Binary | Text;
constexpr unsigned Description = Bits(FrameAnalysisOptions::FMT_DESC);
constexpr unsigned Fmt2dDds = Bits(FrameAnalysisOptions::FMT_2D_DDS);
constexpr unsigned Fmt2dJps = Bits(FrameAnalysisOptions::FMT_2D_JPS);
constexpr unsigned Fmt2dAuto = Bits(FrameAnalysisOptions::FMT_2D_AUTO);
constexpr unsigned TextureImageFormats = Fmt2dDds | Fmt2dJps | Fmt2dAuto;
constexpr unsigned ClearRt = Bits(FrameAnalysisOptions::CLEAR_RT);
constexpr unsigned FilenameReg = Bits(FrameAnalysisOptions::FILENAME_REG);
constexpr unsigned FilenameHandle = Bits(FrameAnalysisOptions::FILENAME_HANDLE);
constexpr unsigned Mono = Bits(FrameAnalysisOptions::MONO);
constexpr unsigned Hold = Bits(FrameAnalysisOptions::HOLD);
constexpr unsigned DumpOnUnmap = Bits(FrameAnalysisOptions::DUMP_ON_UNMAP);
constexpr unsigned DumpOnUpdate = Bits(FrameAnalysisOptions::DUMP_ON_UPDATE);
constexpr unsigned DeferredCtxImmediate = Bits(FrameAnalysisOptions::DEFRD_CTX_IMM);
constexpr unsigned DeferredCtxAccurate = Bits(FrameAnalysisOptions::DEFRD_CTX_DELAY);
constexpr unsigned ShareDeduped = Bits(FrameAnalysisOptions::SHARE_DEDUPED);
constexpr unsigned Symlink = Bits(FrameAnalysisOptions::SYMLINK);
constexpr unsigned Deprecated = Bits(FrameAnalysisOptions::DEPRECATED);
// Explicit dump commands can encode a named file texture as a JPEG preview.
constexpr unsigned NamedTextureFormats = Bits(FrameAnalysisOptions::FMT_2D_MASK) & ~Description;
constexpr unsigned Supported = All | Indirect | Persist | BothFormats | Description |
	TextureImageFormats | ClearRt | FilenameReg | FilenameHandle | Mono | Hold |
	DumpOnUnmap | DumpOnUpdate | DeferredCtxImmediate | DeferredCtxAccurate |
	ShareDeduped | Symlink | Deprecated;
constexpr unsigned DefaultOptions = All | BothFormats;

constexpr unsigned BufferFormats(unsigned options)
{
	return migoto::DefaultFrameAnalysisFormats(options, true, FrameAnalysisOptions::FMT_2D_DDS) & BothFormats;
}

constexpr unsigned TextureFormats(unsigned options)
{
	return migoto::DefaultFrameAnalysisFormats(options, true, FrameAnalysisOptions::FMT_2D_DDS) & TextureImageFormats;
}

constexpr bool TextureDds(unsigned options)
{
	return (TextureFormats(options) & (Fmt2dDds | Fmt2dAuto)) != 0;
}

constexpr bool TextureJpeg(unsigned options)
{
	return (TextureFormats(options) & (Fmt2dJps | Fmt2dAuto)) != 0;
}

constexpr bool HasAnyTextureFormat(unsigned options)
{
	return TextureFormats(options) != 0;
}
} // namespace DX12AnalysisOptions

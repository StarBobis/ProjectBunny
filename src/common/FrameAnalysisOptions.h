#pragma once

#include <cstddef>
#include "util_min.h"

enum class FrameAnalysisOptions {
	INVALID         = 0,

	// Bind selection:
	DUMP_RT         = 0x00000001,
	DUMP_DEPTH      = 0x00000002,
	DUMP_SRV        = 0x00000004,
	DUMP_CB         = 0x00000008,
	DUMP_VB         = 0x00000010,
	DUMP_IB         = 0x00000020,

	// Format selection:
	FMT_2D_AUTO     = 0x00000040,
	FMT_2D_JPS      = 0x00000080,
	FMT_2D_DDS      = 0x00000100,
	FMT_BUF_BIN     = 0x00000200,
	FMT_BUF_TXT     = 0x00000400,
	FMT_DESC        = 0x00000800,

	// Masks:
	DUMP_XB_MASK    = 0x00000038, // CB+VB+IB, to check if a user specified any of these
	FMT_2D_MASK     = 0x000009c0, // Mask of Texture2D formats
	FMT_BUF_MASK    = 0x00000e00, // Mask of Buffer formats

	// Legacy bind + format combo options:
	DUMP_RT_JPS     = 0x00000081,
	DUMP_RT_DDS     = 0x00000301,
	DUMP_DEPTH_JPS  = 0x00000082,
	DUMP_DEPTH_DDS  = 0x00000302,
	DUMP_TEX_JPS    = 0x00000084,
	DUMP_TEX_DDS    = 0x00000304,
	DUMP_CB_TXT     = 0x00000408,
	DUMP_VB_TXT     = 0x00000410,
	DUMP_IB_TXT     = 0x00000420,

	// Misc options:
	CLEAR_RT        = 0x00001000,
	FILENAME_REG    = 0x00002000,
	FILENAME_HANDLE = 0x00004000,
	PERSIST         = 0x00008000, // Used by shader/texture triggers
	MONO            = 0x00020000,
	STEREO_MASK     = 0x00030000,
	HOLD            = 0x00040000,
	DUMP_ON_UNMAP   = 0x00080000,
	DUMP_ON_UPDATE  = 0x00100000,
	SHARE_DEDUPED   = 0x00200000,
	DEFRD_CTX_IMM   = 0x00400000,
	DEFRD_CTX_DELAY = 0x00800000,
	DEFRD_CTX_MASK  = 0x00c00000,
	SYMLINK         = 0x01000000,
	DUMP_INDIRECT   = 0x02000000,
	DEPRECATED      = (signed)0x80000000,
};
inline EnumName_t<const wchar_t *, FrameAnalysisOptions> FrameAnalysisOptionNames[] = {
	// Bind flag selection:
	{L"dump_rt", FrameAnalysisOptions::DUMP_RT},
	{L"dump_depth", FrameAnalysisOptions::DUMP_DEPTH},
	{L"dump_tex", FrameAnalysisOptions::DUMP_SRV},
	{L"dump_cb", FrameAnalysisOptions::DUMP_CB},
	{L"dump_vb", FrameAnalysisOptions::DUMP_VB},
	{L"dump_ib", FrameAnalysisOptions::DUMP_IB},
	{L"dump_indirect", FrameAnalysisOptions::DUMP_INDIRECT},

	// Texture2D format selection:
	{L"jps", FrameAnalysisOptions::FMT_2D_JPS},
	{L"jpg", FrameAnalysisOptions::FMT_2D_JPS},
	{L"jpeg", FrameAnalysisOptions::FMT_2D_JPS},
	{L"dds", FrameAnalysisOptions::FMT_2D_DDS},
	{L"jps_dds", FrameAnalysisOptions::FMT_2D_AUTO},
	{L"jpg_dds", FrameAnalysisOptions::FMT_2D_AUTO},
	{L"jpeg_dds", FrameAnalysisOptions::FMT_2D_AUTO},

	// Buffer format selection:
	{L"buf", FrameAnalysisOptions::FMT_BUF_BIN},
	{L"txt", FrameAnalysisOptions::FMT_BUF_TXT},

	{L"desc", FrameAnalysisOptions::FMT_DESC},

	// Misc options:
	{L"clear_rt", FrameAnalysisOptions::CLEAR_RT},
	{L"persist", FrameAnalysisOptions::PERSIST},
	{L"mono", FrameAnalysisOptions::MONO},
	{L"filename_reg", FrameAnalysisOptions::FILENAME_REG},
	{L"filename_handle", FrameAnalysisOptions::FILENAME_HANDLE},
	{L"log", FrameAnalysisOptions::DEPRECATED}, // Left in the list for backwards compatibility, but this is now always enabled
	{L"hold", FrameAnalysisOptions::HOLD},
	{L"dump_on_unmap", FrameAnalysisOptions::DUMP_ON_UNMAP},
	{L"dump_on_update", FrameAnalysisOptions::DUMP_ON_UPDATE},
	{L"deferred_ctx_immediate", FrameAnalysisOptions::DEFRD_CTX_IMM},
	{L"deferred_ctx_accurate", FrameAnalysisOptions::DEFRD_CTX_DELAY},
	{L"share_dupes", FrameAnalysisOptions::SHARE_DEDUPED},
	{L"symlink", FrameAnalysisOptions::SYMLINK},

	// Legacy combo options:
	{L"dump_rt_jps", FrameAnalysisOptions::DUMP_RT_JPS},
	{L"dump_rt_dds", FrameAnalysisOptions::DUMP_RT_DDS},
	{L"dump_depth_jps", FrameAnalysisOptions::DUMP_DEPTH_JPS}, // Doesn't work yet
	{L"dump_depth_dds", FrameAnalysisOptions::DUMP_DEPTH_DDS},
	{L"dump_tex_jps", FrameAnalysisOptions::DUMP_TEX_JPS},
	{L"dump_tex_dds", FrameAnalysisOptions::DUMP_TEX_DDS},
	{L"dump_cb_txt", FrameAnalysisOptions::DUMP_CB_TXT},
	{L"dump_vb_txt", FrameAnalysisOptions::DUMP_VB_TXT},
	{L"dump_ib_txt", FrameAnalysisOptions::DUMP_IB_TXT},

	{nullptr, FrameAnalysisOptions::INVALID} // End of list marker
};

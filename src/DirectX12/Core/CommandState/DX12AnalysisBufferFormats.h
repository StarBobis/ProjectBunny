#pragma once

namespace DX12AnalysisOptions {
// DX11 bind-selection bits. dump_rt includes both RTV and UAV bindings.
enum Binding : unsigned { Rt = 1, Depth = 2, Srv = 4, Cb = 8, Vb = 16, Ib = 32, All = 63, Persist = 0x8000 };
constexpr unsigned Binary = 0x200, Text = 0x400, BothFormats = Binary | Text;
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

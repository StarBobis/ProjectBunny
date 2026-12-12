#pragma once

#include <cstdint>
#include <vector>

struct DX12DxbcDisassemblyOptions {
	bool patchCbOffsets = false;
	bool showCustomData = false;
};

bool DX12DisassembleDxbc(std::vector<std::uint8_t> &bytes, std::vector<std::uint8_t> &listing,
	DX12DxbcDisassemblyOptions options);

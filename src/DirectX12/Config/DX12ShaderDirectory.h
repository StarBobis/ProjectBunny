#pragma once

#include <string>

namespace Bunny { class IniDocument; }

// Early startup and diagnostics-only reloads can select the F9 destination
// before, or without, building the full mod index.
void DX12SetShaderDumpDirectory(const Bunny::IniDocument &ini, const wchar_t *configPath,
	bool evaluateListingOption = true);
std::wstring DX12GetShaderFixesDirectory(bool *patchCbOffsets = nullptr);

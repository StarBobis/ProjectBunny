#pragma once

#include <Windows.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

DxcCreateInstanceProc DX12DxilToolFactory(bool signingValidator = false);
// ShaderRegex sees the same UTF-8 instruction listing as the F9 shader dump.
Microsoft::WRL::ComPtr<IDxcBlobUtf8> DX12DisassembleDxil(std::span<const uint8_t> bytecode);
std::string_view DX12DxilDisassemblerVersion();
Microsoft::WRL::ComPtr<IDxcBlob> DX12AssembleDxilReplacement(std::span<const uint8_t> original,
	std::string_view listing, std::string &diagnostics, std::string_view originalListing = {},
	int configuredIniParamsRegister = 120);
bool DX12ValidateCachedDxilReplacement(std::span<const uint8_t> original, std::span<const uint8_t> cached,
	int configuredIniParamsRegister = 120);

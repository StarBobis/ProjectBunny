#pragma once

#include <Windows.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <cstdint>
#include <span>
#include <string_view>

// ShaderRegex sees the same UTF-8 instruction listing as the F9 shader dump.
Microsoft::WRL::ComPtr<IDxcBlobUtf8> DX12DisassembleDxil(std::span<const uint8_t> bytecode);
std::string_view DX12DxilDisassemblerVersion();

// DX12ShaderModelParse: pure DXBC/DXIL container helpers for the shader dump.
// No D3D12/DXGI types live here on purpose: the audit executable in
// src/DirectX12/tests includes this header and therefore exercises the exact
// production rules instead of a copy of them.
#pragma once

#include "DxbcShaderModel.h"

namespace dx12_shader_parse {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) noexcept
{
	return migoto::MakeFourCC(a, b, c, d);
}

inline bool ReadU32LE(const uint8_t *data, size_t size, size_t offset, uint32_t *value) noexcept
{
	return migoto::ReadU32LE(data, size, offset, value);
}

inline const char *ShaderKindPrefix(uint32_t kind) noexcept
{
	return migoto::ShaderKindPrefix(kind, nullptr);
}

inline bool FormatShaderModel(uint32_t kind, uint32_t major, uint32_t minor, std::string *model)
{
	return migoto::FormatShaderModel(kind, major, minor, model, nullptr);
}

// F-201b: forward with DX12's FirstToLast scan order and strict unknown-kind rejection.
inline bool GetDxbcShaderModel(const void *data, size_t size, std::string *model)
{
	return migoto::GetDxbcShaderModel(data, size, model, migoto::ScanOrder::FirstToLast, nullptr);
}

inline bool GetDxilShaderModel(const void *data, size_t size, std::string *model)
{
	return migoto::GetDxilShaderModel(data, size, model, migoto::ScanOrder::FirstToLast, nullptr);
}

// Production order: a DXIL chunk wins over the legacy DXBC code chunk.
inline bool GetShaderModelFromBytes(const void *data, size_t size, std::string *model)
{
	return migoto::GetShaderModel(data, size, model, migoto::ScanOrder::FirstToLast, nullptr);
}

} // namespace dx12_shader_parse

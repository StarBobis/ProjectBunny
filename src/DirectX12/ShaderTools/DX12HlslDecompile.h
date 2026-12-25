#pragma once

#include "../Config/DX12ShaderDirectory.h"
#include <cstdint>
#include <span>
#include <string>

struct DX12HlslDecompileOptions
{
	int exportLevel = 1; // 1 = HLSL, 2 = HLSL + Original ASM, 3 = HLSL + Original ASM + Recompiled ASM
	int iniParamsRegister = 120;
	bool patchCbOffsets = false;
	bool showCustomData = false;
	std::string overrideShaderModel;
	std::wstring sourcePath;
	int includeMode = 0;
	DX12DecompilerAutoFixSettings autoFix;
};

// Decompile an SM4/SM5 DXBC shader binary into HLSL source (with optional ASM comments
// controlled by exportLevel 1..3). Returns false cleanly for SM6 DXIL or invalid bytecode.
bool DX12DecompileDxbcToHlsl(
	std::span<const uint8_t> bytecode,
	const DX12HlslDecompileOptions &options,
	std::string &outSource,
	std::string *outShaderModel = nullptr,
	std::string *outDiagnostics = nullptr);

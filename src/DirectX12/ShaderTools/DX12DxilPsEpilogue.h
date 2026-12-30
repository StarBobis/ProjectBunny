#pragma once

#include <Windows.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

enum class DX12PsEpilogueColorSpace : uint8_t {
	Direct = 0,
	AutoUnpremultiply = 1,
};

struct DX12PsEpilogueTexUvStOverride {
	uint32_t texSlot = 0;
	uint32_t condSlot = 0;
	uint32_t condComp = 0;
	std::string condOp = "ogt";
	std::string condVal = "1.500000e+00";
	uint32_t uvSlot = 0;
};

struct DX12PsEpilogueTexMaskOverride {
	uint32_t texSlot = 0;
	uint32_t condSlot = 0;
	uint32_t condComp = 0;
	std::string condOp = "ogt";
	std::string condVal = "1.500000e+00";
	uint32_t srcComp = 3;
};

struct DX12ParsedPsEpilogue {
	bool usesIniParamsBuffer = false;
	DX12PsEpilogueColorSpace space = DX12PsEpilogueColorSpace::AutoUnpremultiply;
	std::vector<uint32_t> texSampleSlots;
	std::vector<DX12PsEpilogueTexUvStOverride> texUvStOverrides;
	std::vector<DX12PsEpilogueTexMaskOverride> texMaskOverrides;
	std::vector<std::string> declares;
	std::string outR = "${in_r}";
	std::string outG = "${in_g}";
	std::string outB = "${in_b}";
	std::string outA = "${in_a}";
	std::vector<std::string> bodyLines;
};

// Shared DXIL declaration & !dx.resources metadata injectors implemented in DX12ShaderRegexMatch.cpp.
inline constexpr uint32_t kPbIniParamsRootCbvReg = 0u;
inline constexpr uint32_t kPbIniParamsRootCbvSpace = 120u;
inline constexpr uint32_t kPbIniParamsRootCbvFloat4Count = 512u;
inline constexpr uint32_t kPbIniParamsRootCbvSizeBytes = kPbIniParamsRootCbvFloat4Count * 16u;

bool DX12PlanDxilIniParamsRangeId(std::string_view listing, const std::vector<std::string> &declarations,
	int configuredIniParamsRegister, uint32_t &outPrimaryId);
bool DX12PlanDxilIniParamsRootCbvRangeId(std::string_view listing, uint32_t &outCbvRangeId);
bool DX12InsertDxilIniParamsRootCbv(std::string &listing, int dxilMinor);
bool DX12InsertDxilDeclarations(std::string &listing, const std::vector<std::string> &declarations,
	int dxilMinor, bool &insertedResources);

// Parses a PB_DXIL_EPILOGUE_V1 (.dxilp) specification from UTF-8 text.
bool DX12ParseDxilPsEpilogue(std::string_view text, DX12ParsedPsEpilogue &out, std::string &diagnostics);

// Splices a parsed SV_Target0 output epilogue into a retail SM6 DXIL Pixel Shader container
// and re-assembles/signs the container via DX12AssembleDxilReplacement.
Microsoft::WRL::ComPtr<IDxcBlob> DX12ApplyDxilPsEpilogueFromSpec(
	std::span<const uint8_t> originalPsDxil, const DX12ParsedPsEpilogue &epilogue,
	int configuredIniParamsRegister, std::string &diagnostics);

// File-backed cached entry point used by caller-scope CustomShader PSO derivation.
bool DX12ApplyDxilPsEpilogueFile(
	std::span<const uint8_t> originalPsDxil, const std::wstring &epiloguePath,
	int configuredIniParamsRegister, std::vector<uint8_t> &outPatchedDxil,
	std::string &diagnostics);

void DX12ClearDxilPsEpilogueCache();

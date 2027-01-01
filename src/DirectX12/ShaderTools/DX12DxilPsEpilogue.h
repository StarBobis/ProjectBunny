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

struct DX12PsEpilogueAlbedoNdvBasis {
	bool enabled = false;
	uint32_t texSlot = 3u;
	float n0 = 0.08f; // grazing ndv node -> auxGrazeSlot (space120)
	float n1 = 0.55f; // mid ndv node -> original texSlot (ps-t3 fallback)
	float n2 = 1.00f; // facing ndv node -> auxFaceSlot (space120)
	uint32_t auxGrazeSlot = 0u;
	uint32_t auxFaceSlot = 1u;
	// Optional post-albedo cel-shadow ramp softening & post-gamma paint blend (mask carried in auxGraze.a).
	bool celSoften = false;
	float celBase = 0.85f;
	float celNdl = 0.14f;
	bool paintBlend = false;
	float paintBlendWeight = 0.0f;
	float paintBase = 0.75f;
	float paintNdl = 0.098039f;
};

enum class DX12DxilInlineStageKind : uint8_t {
	ToonAlbedo = 0,
	ToonCelShade = 1,
	ToonPaint = 2,
	ToonRim = 3,
	ToonMrtO2W = 4,
	OutlineMain = 5,
};

struct DX12DxilInlineStageSpec {
	DX12DxilInlineStageKind kind = DX12DxilInlineStageKind::ToonAlbedo;
	std::string blobRelPath;
	bool optional = false;
	std::vector<uint8_t> dxilBytes;
};

struct DX12ParsedPsEpilogue {
	bool usesIniParamsBuffer = false;
	uint32_t auxSrvCount = 0u;
	uint32_t carryFloat4Count = 0u;
	DX12PsEpilogueAlbedoNdvBasis albedoNdvBasis{};
	DX12PsEpilogueColorSpace space = DX12PsEpilogueColorSpace::AutoUnpremultiply;
	std::vector<uint32_t> texSampleSlots;
	std::vector<DX12PsEpilogueTexUvStOverride> texUvStOverrides;
	std::vector<DX12PsEpilogueTexMaskOverride> texMaskOverrides;
	std::vector<DX12DxilInlineStageSpec> inlineStages;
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
inline constexpr uint32_t kPbAuxSrvSpace = 120u;
inline constexpr uint32_t kPbMaxAuxSrvCount = 16u;

bool DX12PlanDxilIniParamsRangeId(std::string_view listing, const std::vector<std::string> &declarations,
	int configuredIniParamsRegister, uint32_t &outPrimaryId);
bool DX12PlanDxilIniParamsRootCbvRangeId(std::string_view listing, uint32_t &outCbvRangeId);
bool DX12InsertDxilIniParamsRootCbv(std::string &listing, int dxilMinor);
bool DX12PlanDxilAuxSrvRangeIds(std::string_view listing, uint32_t auxSrvCount,
	std::vector<uint32_t> &outSrvRangeIds);
bool DX12InsertDxilAuxSrvs(std::string &listing, int dxilMinor, uint32_t auxSrvCount);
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

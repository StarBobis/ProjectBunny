#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Bunny { class IniDocument; }

enum class DX12ShaderHashType : uint32_t {
	Fnv = 0,       // "3dmigoto" (default 64-bit FNV-1a over full shader bytecode)
	Embedded = 1,  // "embedded" (16-byte DXBC/DXIL container hash byteswapped to uint64)
	Bytecode = 2,  // "bytecode" (CRC32C over whitelisted DXBC/DXIL bytecode + signature chunks)
};

struct DX12DecompilerAutoFixSettings {
	bool fixSvPosition = false;
	bool recompileVs = false;
	char zRepairDepthTextureReg1 = '\0';
	char zRepairDepthTextureReg2 = '\0';
	std::string zRepairDepthTexture1;
	std::string zRepairDepthTexture2;
	std::vector<std::string> zRepairDependencies1;
	std::vector<std::string> zRepairDependencies2;
	std::string zRepairZPosCalc1;
	std::string zRepairZPosCalc2;
	std::string zRepairPositionTexture;
	bool zRepairDepthBuffer = false;
	uint32_t zBufferHashToInject = 0;
	std::vector<std::string> invTransforms;
	std::string zRepairWorldPosCalc;
	std::string backProjectVector1;
	std::string backProjectVector2;
	std::string objectPosId1;
	std::string objectPosId2;
	std::string objectPosMul1;
	std::string objectPosMul2;
	std::string matrixPosId1;
	std::string matrixPosMul1;
};

struct DX12ShaderExportConfig {
	std::wstring cacheDirectory;
	int exportHlsl = 0;       // 0=off, 1=HLSL, 2=HLSL+OriginalASM, 3=HLSL+OriginalASM+RecompiledASM
	int iniParamsRegister = 120;
	bool exportShaders = false;
	bool exportBinary = false;
	bool exportFixed = false;
	bool dumpUsage = false;
	bool patchCbOffsets = false;
	bool disassembleUndecipherableCustomData = false;
	int includeMode = 0;
	DX12DecompilerAutoFixSettings autoFix;
};

// Early startup and diagnostics-only reloads can select the F9 destination
// before, or without, building the full mod index.
void DX12SetShaderDumpDirectory(const Bunny::IniDocument &ini, const wchar_t *configPath,
	bool evaluateListingOption = true);
std::wstring DX12GetShaderFixesDirectory(bool *patchCbOffsets = nullptr);

void DX12SetShaderHashType(DX12ShaderHashType type);
DX12ShaderHashType DX12GetShaderHashType();

void DX12SetTextureHashVersion(int version);
int DX12GetTextureHashVersion();

void DX12SetShaderExportConfig(const DX12ShaderExportConfig &config);
DX12ShaderExportConfig DX12GetShaderExportConfig();
struct D3D12_RESOURCE_DESC;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
class DX12SimulateContext;

bool DX12DumpShaderUsageIfEnabled(const wchar_t *overrideDir = nullptr);
bool DX12DumpShaderUsageToDirectory(const wchar_t *dir);
void DX12RecordShaderRuntimeUsage(uint64_t shaderHash, const char *bindPrefix, uint32_t slot, uint32_t resourceHash);
void DX12RecordShaderOutputUsage(uint64_t shaderHash, bool isDepth, uint32_t resourceHash);
void DX12RecordResourceUsageSummary(const char *tag, uint32_t resourceHash, uint32_t origHash, bool contaminated, const D3D12_RESOURCE_DESC &desc);
void DX12RecordDrawOrDispatchRuntimeUsage(ID3D12GraphicsCommandList *commandList, DX12SimulateContext *state, bool isCompute);
void DX12RecordCopySourceRuntimeUsage(ID3D12Resource *srcResource);
void DX12ClearShaderRuntimeUsage();
std::vector<uint64_t> DX12GetShaderPeerHashes(const char *stage, uint64_t hash);
std::string DX12ModGetShaderOverrideModel(uint64_t hash);

#include "DX12HlslDecompile.h"
#include "DX12DxbcDisassembly.h"
#include "DX12ShaderModelParse.h"
#include "DecompileHLSL.h"
#include "../../common/FxcShaderCompiler.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <mutex>
#include <cstdio>
#include <vector>

// BinaryDecompiler static library references these globals via src/common/log.h.
FILE *LogFile = nullptr;
bool gLogDebug = false;

namespace {
std::mutex gDecompilerMutex;

struct DecompileCompilerLog
{
	template<class... Args> static void Debug(const char *, Args...) {}
	template<class... Args> static void Info(const char *, Args...) {}
	template<class... Args> static void Warning(const char *, Args...) {}
};

bool DisassembleWithD3DCompiler(const void *data, size_t size, std::string &outText)
{
	outText.clear();
	if (!data || !size)
		return false;
	Microsoft::WRL::ComPtr<ID3DBlob> disassembly;
	const UINT flags = D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS | D3D_DISASM_DISABLE_DEBUG_INFO;
	if (FAILED(D3DDisassemble(data, size, flags, nullptr, &disassembly)) || !disassembly || !disassembly->GetBufferSize())
		return false;
	const char *ptr = static_cast<const char *>(disassembly->GetBufferPointer());
	size_t len = disassembly->GetBufferSize();
	while (len > 0 && ptr[len - 1] == '\0')
		--len;
	outText.assign(ptr, len);
	return !outText.empty();
}

bool DisassembleForRecompiledComment(std::span<const uint8_t> bytes, bool patchCbOffsets, bool showCustomData, std::string &outText)
{
	if (patchCbOffsets || showCustomData) {
		std::vector<uint8_t> copy(bytes.begin(), bytes.end());
		std::vector<uint8_t> listing;
		if (DX12DisassembleDxbc(copy, listing, {patchCbOffsets, showCustomData})) {
			outText.assign(reinterpret_cast<const char *>(listing.data()), listing.size());
			return !outText.empty();
		}
	}
	return DisassembleWithD3DCompiler(bytes.data(), bytes.size(), outText);
}
}

bool DX12DecompileDxbcToHlsl(
	std::span<const uint8_t> bytecode,
	const DX12HlslDecompileOptions &options,
	std::string &outSource,
	std::string *outShaderModel,
	std::string *outDiagnostics)
{
	outSource.clear();
	if (outShaderModel)
		outShaderModel->clear();
	if (outDiagnostics)
		outDiagnostics->clear();
	if (bytecode.empty() || options.exportLevel <= 0)
		return false;

	std::string detectedModel;
	if (!dx12_shader_parse::GetDxbcShaderModel(bytecode.data(), bytecode.size(), &detectedModel) ||
		detectedModel.size() < 5 || (detectedModel[3] != '4' && detectedModel[3] != '5')) {
		if (outDiagnostics)
			*outDiagnostics = "HLSL decompilation supports SM4/SM5 DXBC shaders only";
		return false;
	}

	std::string originalAsm;
	if (!DisassembleWithD3DCompiler(bytecode.data(), bytecode.size(), originalAsm)) {
		if (outDiagnostics)
			*outDiagnostics = "D3DDisassemble failed for DXBC shader";
		return false;
	}

	DecompilerSettings settings;
	settings.StereoParamsReg = -1;
	settings.IniParamsReg = options.iniParamsRegister;
	settings.fixSvPosition = options.autoFix.fixSvPosition;
	settings.recompileVs = options.autoFix.recompileVs;
	settings.ZRepair_DepthTextureReg1 = options.autoFix.zRepairDepthTextureReg1;
	settings.ZRepair_DepthTextureReg2 = options.autoFix.zRepairDepthTextureReg2;
	settings.ZRepair_DepthTexture1 = options.autoFix.zRepairDepthTexture1;
	settings.ZRepair_DepthTexture2 = options.autoFix.zRepairDepthTexture2;
	settings.ZRepair_Dependencies1 = options.autoFix.zRepairDependencies1;
	settings.ZRepair_Dependencies2 = options.autoFix.zRepairDependencies2;
	settings.ZRepair_ZPosCalc1 = options.autoFix.zRepairZPosCalc1;
	settings.ZRepair_ZPosCalc2 = options.autoFix.zRepairZPosCalc2;
	settings.ZRepair_PositionTexture = options.autoFix.zRepairPositionTexture;
	settings.ZRepair_DepthBuffer = options.autoFix.zRepairDepthBuffer;
	settings.InvTransforms = options.autoFix.invTransforms;
	settings.ZRepair_WorldPosCalc = options.autoFix.zRepairWorldPosCalc;
	settings.BackProject_Vector1 = options.autoFix.backProjectVector1;
	settings.BackProject_Vector2 = options.autoFix.backProjectVector2;
	settings.ObjectPos_ID1 = options.autoFix.objectPosId1;
	settings.ObjectPos_ID2 = options.autoFix.objectPosId2;
	settings.ObjectPos_MUL1 = options.autoFix.objectPosMul1;
	settings.ObjectPos_MUL2 = options.autoFix.objectPosMul2;
	settings.MatrixPos_ID1 = options.autoFix.matrixPosId1;
	settings.MatrixPos_MUL1 = options.autoFix.matrixPosMul1;

	ParseParameters params{};
	params.bytecode = bytecode.data();
	params.bytecodeSize = bytecode.size();
	params.decompiled = originalAsm.c_str();
	params.decompiledSize = originalAsm.size();
	params.ZeroOutput = false;
	params.StereoParamsVertexReg = -1;
	params.StereoParamsPixelReg = -1;
	params.G = &settings;

	bool patched = false;
	bool errorOccurred = false;
	std::string shaderModel;
	std::string decompiledCode;
	{
		const std::lock_guard lock(gDecompilerMutex);
		decompiledCode = DecompileBinaryHLSL(params, patched, shaderModel, errorOccurred);
	}
	if (decompiledCode.empty() || errorOccurred) {
		if (outDiagnostics)
			*outDiagnostics = "DecompileBinaryHLSL failed";
		return false;
	}
	if (shaderModel.empty())
		shaderModel = detectedModel;
	if (outShaderModel)
		*outShaderModel = shaderModel;

	outSource = decompiledCode;
	if (options.exportLevel >= 2) {
		std::string originalCommentAsm;
		if ((options.patchCbOffsets || options.showCustomData) &&
			DisassembleForRecompiledComment(bytecode, options.patchCbOffsets, options.showCustomData, originalCommentAsm)) {
			outSource.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Original ASM ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
			outSource.append(originalCommentAsm);
			outSource.append("\n//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
		} else {
			outSource.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Original ASM ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
			outSource.append(originalAsm);
			outSource.append("\n//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
		}
	}
	if (options.exportLevel >= 1) {
		const std::string &compileModel = !options.overrideShaderModel.empty() ?
			options.overrideShaderModel : shaderModel;
		Microsoft::WRL::ComPtr<ID3DBlob> compiled;
		Microsoft::WRL::ComPtr<ID3DBlob> errors;
		HRESULT hr = E_FAIL;
		if (!options.sourcePath.empty()) {
			hr = migoto::CompileShaderWithUnicodePath<DecompileCompilerLog>(
				decompiledCode.data(),
				decompiledCode.size(),
				options.sourcePath.c_str(),
				nullptr,
				"main",
				compileModel.c_str(),
				D3DCOMPILE_OPTIMIZATION_LEVEL3,
				0,
				&compiled,
				&errors,
				options.includeMode);
		} else {
			hr = D3DCompile(
				decompiledCode.data(),
				decompiledCode.size(),
				nullptr,
				nullptr,
				nullptr,
				"main",
				compileModel.c_str(),
				D3DCOMPILE_OPTIMIZATION_LEVEL3,
				0,
				&compiled,
				&errors);
		}
		if (errors && errors->GetBufferSize() > 1 && (FAILED(hr) || options.exportLevel >= 3)) {
			const char *errPtr = static_cast<const char *>(errors->GetBufferPointer());
			size_t errLen = errors->GetBufferSize();
			while (errLen > 0 && errPtr[errLen - 1] == '\0')
				--errLen;
			if (errLen > 0) {
				outSource.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ HLSL errors ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
				outSource.append(errPtr, errLen);
				outSource.append("~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
				if (outDiagnostics)
					outDiagnostics->assign(errPtr, errLen);
			}
		}
		if (options.exportLevel >= 3 && SUCCEEDED(hr) && compiled && compiled->GetBufferSize()) {
			const auto *recompiledBytes = static_cast<const uint8_t *>(compiled->GetBufferPointer());
			std::string recompiledAsm;
			if (DisassembleForRecompiledComment({recompiledBytes, compiled->GetBufferSize()},
					options.patchCbOffsets, options.showCustomData, recompiledAsm)) {
				outSource.append("\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Recompiled ASM ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
				outSource.append(recompiledAsm);
				outSource.append("\n//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
			}
		}
	}
	return true;
}

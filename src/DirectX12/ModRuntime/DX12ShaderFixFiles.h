#pragma once

#include "../Core/CommandState/DX12BinaryPipeline.h"
#include <string>

struct DX12ShaderFixFile {
	std::wstring stem;
	std::string model;
	UINT64 hash = 0;
	std::shared_ptr<const DX12FixedShader> previous;
};

struct DX12ShaderFixOptions {
	bool cacheShaders;
	bool assembleSignatureComments;
	int includeMode;
	UINT64 generation;
};

// An empty selection preserves the game stage. False requests another bind after an I/O failure.
bool DX12ReadShaderFix(const DX12ShaderFixFile &file, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::shared_ptr<const DX12FixedShader> &selected);

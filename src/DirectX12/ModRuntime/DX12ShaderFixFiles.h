#pragma once

#include "../Core/CommandState/DX12BinaryPipeline.h"
#include <string>
#include <mutex>

// The shared DXBC tools have process-wide instruction tables.
inline std::mutex gDX12ShaderAssemblyLock;

struct DX12ShaderFixFile {
	std::wstring stem;
	std::string model;
	UINT64 hash = 0;
	std::shared_ptr<const DX12FixedShader> previous;
	std::shared_ptr<const DX12FixedShader> regexPatch;
};

struct DX12ShaderFixOptions {
	bool cacheShaders;
	bool assembleSignatureComments;
	int includeMode;
	UINT64 generation;
	bool exportFixed = false;
	std::wstring cacheDirectory;
};

// An empty selection preserves the game stage. False requests another bind after an I/O failure.
bool DX12ReadShaderFix(const DX12ShaderFixFile &file, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::shared_ptr<const DX12FixedShader> &selected);

class DX12StoredPso;
using DX12PipelineShaderFiles = std::array<DX12ShaderFixFile, std::tuple_size_v<DX12FixedShaderStages>>;

enum class DX12ShaderFixResolution { Ready, Retry, RetryWithPrevious };

DX12ShaderFixResolution DX12CreateShaderFixPipeline(const DX12StoredPso &source, const DX12PipelineShaderFiles &files,
	const DX12ShaderFixOptions &options, const DX12BinaryPipeline *history, DX12BinaryPipeline &result, std::wstring &warning);

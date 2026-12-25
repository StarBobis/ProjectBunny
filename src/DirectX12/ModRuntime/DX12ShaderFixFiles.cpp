#include "DX12ShaderFixFiles.h"
#include "DX12ModRuntimeInternal.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "ShaderTools/DX12DxbcDisassembly.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "D3D_Shaders/stdafx.h"
#include "../../common/FxcShaderCompiler.h"
#include "../../common/ShaderBinaryCache.h"
#include "../../common/StagedFile.h"
#include <io.h>
#include <wrl/wrappers/corewrappers.h>

bool DX12DisassembleDxbc(std::vector<uint8_t> &bytes, std::vector<uint8_t> &listing, DX12DxbcDisassemblyOptions options)
{
	// The disassembler records previously unseen encodings in global instruction tables.
	const std::lock_guard lock(gDX12ShaderAssemblyLock);
	try {
		return SUCCEEDED(disassembler(&bytes, &listing, nullptr, 0, true, options.showCustomData,
			options.patchCbOffsets)) && !listing.empty();
	} catch ([[maybe_unused]] const std::exception &error) {
		DX12_LOG("DX12Shader", "dxbc_disassembly=%s", error.what());
		return false;
	}
}

namespace {
using Microsoft::WRL::Wrappers::FileHandle;
enum class ReadResult { Absent, Ready, Failed, CompileError };

struct CompilerLog {
	template<class... Args> static void Debug(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
	template<class... Args> static void Info(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
	template<class... Args> static void Warning(const char *format, Args... args) { DX12_LOG_TEXT(format, args...); }
};

ReadResult OpenShader(const std::wstring &path, FileHandle &file)
{
	file.Attach(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (file.IsValid())
		return ReadResult::Ready;
	const DWORD error = GetLastError();
	return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ReadResult::Absent : ReadResult::Failed;
}

template<class Buffer>
bool ReadContents(HANDLE file, Buffer &buffer)
{
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > MAXDWORD)
		return false;
	buffer.resize(static_cast<size_t>(size.QuadPart));
	if (buffer.empty())
		return true;
	DWORD read = 0;
	if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) && read == buffer.size())
		return true;
	buffer.clear();
	return false;
}

ReadResult ReadBinary(const std::wstring &path, std::vector<unsigned char> &bytes)
{
	FileHandle file;
	const auto opened = OpenShader(path, file);
	if (opened != ReadResult::Ready)
		return opened;
	FILETIME time{};
	if (migoto::CheckShaderCacheTimestamp(file.Get(), path.c_str(), time) == migoto::ShaderCacheTimestamp::Stale)
		return ReadResult::Absent;
	return ReadContents(file.Get(), bytes) && !bytes.empty() ? ReadResult::Ready : ReadResult::Failed;
}

bool CacheShader(const std::wstring &path, const FILETIME &stamp, UINT64 generation,
	const std::vector<unsigned char> &bytes)
{
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, path, _wfopen_s, L"wbx") != 0)
		return false;
	const bool written = fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() && fflush(file) == 0 &&
		SetFileTime(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), nullptr, nullptr, &stamp);
	if (fclose(file) != 0 || !written)
		return false;
	// An older compilation must not publish its selected model after F10.
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const bool published = generation == gShaderFixGeneration && staged.Replace(path) == ERROR_SUCCESS;
	ReleaseSRWLockShared(&gModLock);
	return published;
}

void CacheIfEnabled(const DX12ShaderFixOptions &options, HANDLE sourceFile, const std::wstring &path,
	const std::vector<unsigned char> &bytes)
{
	FILETIME stamp{};
	if (options.cacheShaders && GetFileTime(sourceFile, nullptr, nullptr, &stamp) &&
		!CacheShader(path, stamp, options.generation, bytes))
		DX12_LOG_TEXT("ShaderFixes: could not publish cache for %S\n", path.c_str());
}

void ExportFixedBinaryIfEnabled(const DX12ShaderFixOptions &options, const std::wstring &stem,
	const std::vector<unsigned char> &bytes)
{
	if (!options.exportFixed || options.cacheDirectory.empty() || bytes.empty())
		return;
	std::error_code dirError;
	std::filesystem::create_directories(options.cacheDirectory, dirError);
	if (dirError)
		return;
	const auto filename = std::filesystem::path(stem).filename().wstring() + L"_fixed.bin";
	const auto destination = (std::filesystem::path(options.cacheDirectory) / filename).native();
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, destination, _wfopen_s, L"wbx") != 0)
		return;
	const bool written = fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
	if (fclose(file) != 0 || !written)
		return;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (options.generation == gShaderFixGeneration)
		staged.Replace(destination);
	ReleaseSRWLockShared(&gModLock);
}

void ReportShaderDiagnostic(const std::wstring &path, const std::string &details, const wchar_t *message)
{
	DX12_LOG_TEXT("ShaderFixes %S: %S: %s\n", message, path.c_str(), details.c_str());
	auto warning = std::wstring(L"ShaderFixes ") + message + L": " + std::filesystem::path(path).filename().wstring();
	if (!details.empty()) {
		const auto firstLine = details.substr(0, details.find_first_of("\r\n"));
		warning += L" — " + migoto::DecodeShaderString(firstLine.c_str(), CP_UTF8);
	}
	DX12OverlayStatusState::SetWarning(warning.c_str());
}

void WarnIfConflictingShaderFixExists(const std::wstring &stem)
{
	const auto exists = [](const std::wstring &p) {
		const DWORD attrs = GetFileAttributesW(p.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
	};
	const bool hasHlsl = exists(stem + L"_replace.txt") || exists(stem + L"_replace.bin");
	const bool hasAsm = exists(stem + L".txt") || exists(stem + L".bin");
	if (hasHlsl && hasAsm) {
		const std::wstring name = std::filesystem::path(stem).filename().wstring();
		const std::wstring msg = L"WARNING: Conflicting ShaderFixes files for " + name +
			L" (both _replace and assembly exist); HLSL takes precedence";
		DX12_LOG_TEXT("%S\n", msg.c_str());
		DX12OverlayStatusState::SetWarning(msg.c_str());
	}
}

ReadResult CompileHlsl(const DX12ShaderFixFile &fix, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::vector<unsigned char> &bytes)
{
	const auto path = fix.stem + L"_replace.txt";
	FileHandle file;
	const auto opened = OpenShader(path, file);
	if (opened != ReadResult::Ready)
		return opened;
	std::string source;
	if (!ReadContents(file.Get(), source))
		return ReadResult::Failed;
	std::string model;
	const bool known = dx12_shader_parse::GetShaderModelFromBytes(original.pShaderBytecode, original.BytecodeLength, &model);
	const auto &target = fix.model.empty() ? model : fix.model;
	Bunny::DX12CustomShaderBytecode code;
	std::string diagnostics;
	if (known && target.size() >= 5 && target.compare(0, 3, model, 0, 3) == 0) {
		if (target[3] == '6') {
			code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(
				source, path, target.c_str(), diagnostics, options.includeMode);
		} else {
			Microsoft::WRL::ComPtr<ID3DBlob> blob, messages;
			const auto hr = migoto::CompileShaderWithUnicodePath<CompilerLog>(source.data(), source.size(), path.c_str(),
				nullptr, "main", target.c_str(), D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &messages, options.includeMode);
			if (messages && messages->GetBufferSize())
				diagnostics.assign(static_cast<const char *>(messages->GetBufferPointer()), messages->GetBufferSize());
			if (SUCCEEDED(hr) && blob)
				code = Bunny::DX12CustomShaderBytecode::FromD3DCompile(blob.Detach());
		}
	}
	if (!code) {
		ReportShaderDiagnostic(path, target + ": " + diagnostics, L"compile failed");
		return ReadResult::CompileError;
	}
	const auto *first = static_cast<const unsigned char *>(code.data);
	bytes.assign(first, first + code.size);
	CacheIfEnabled(options, file.Get(), fix.stem + L"_replace.bin", bytes);
	ExportFixedBinaryIfEnabled(options, fix.stem, bytes);
	return ReadResult::Ready;
}

ReadResult AssembleShader(const DX12ShaderFixFile &fix, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::vector<unsigned char> &bytes)
{
	const auto path = fix.stem + L".txt";
	FileHandle file;
	const auto opened = OpenShader(path, file);
	if (opened != ReadResult::Ready)
		return opened;
	std::string model;
	if (!dx12_shader_parse::GetShaderModelFromBytes(original.pShaderBytecode, original.BytecodeLength, &model) ||
		model.size() < 5) {
		ReportShaderDiagnostic(path, "Unknown shader model for game shader", L"assembly failed");
		return ReadResult::CompileError;
	}

	if (model[3] >= '6') {
		std::string source;
		if (!ReadContents(file.Get(), source))
			return ReadResult::Failed;
		std::string_view listing(source);
		if (listing.size() >= 3 &&
			static_cast<unsigned char>(listing[0]) == 0xEF &&
			static_cast<unsigned char>(listing[1]) == 0xBB &&
			static_cast<unsigned char>(listing[2]) == 0xBF) {
			listing.remove_prefix(3);
		}
		std::string diagnostics;
		const std::span<const uint8_t> originalBytes(
			static_cast<const uint8_t *>(original.pShaderBytecode), original.BytecodeLength);
		const auto assembled = DX12AssembleDxilReplacement(originalBytes, listing, diagnostics, {},
			gConfiguredIniParamsRegister.load(std::memory_order_relaxed));
		if (!assembled || !assembled->GetBufferSize()) {
			ReportShaderDiagnostic(path, diagnostics.empty() ? "DXIL assembly failed" : diagnostics, L"assembly failed");
			return ReadResult::CompileError;
		}
		const auto *begin = static_cast<const unsigned char *>(assembled->GetBufferPointer());
		bytes.assign(begin, begin + assembled->GetBufferSize());
		CacheIfEnabled(options, file.Get(), fix.stem + L".bin", bytes);
		ExportFixedBinaryIfEnabled(options, fix.stem, bytes);
		return ReadResult::Ready;
	}

	if (model[3] != '4' && model[3] != '5') {
		ReportShaderDiagnostic(path, "Assembly requires an SM4, SM5 or SM6 game shader", L"assembly failed");
		return ReadResult::CompileError;
	}

	std::vector<char> source;
	if (!ReadContents(file.Get(), source))
		return ReadResult::Failed;
	std::vector<AssemblerParseError> warnings;
	try {
		// DX11 tolerates individual line errors on initial creation, but a live edit is all-or-nothing.
		const std::lock_guard lock(gDX12ShaderAssemblyLock);
		bytes = AssembleFluganWithOptionalSignatureParsing(&source, options.assembleSignatureComments,
			original.pShaderBytecode, original.BytecodeLength, fix.previous ? nullptr : &warnings);
		std::string assembledModel;
		if (!dx12_shader_parse::GetDxbcShaderModel(bytes.data(), bytes.size(), &assembledModel) ||
			(assembledModel[3] != '4' && assembledModel[3] != '5') || assembledModel.compare(0, 3, model, 0, 3))
			throw std::invalid_argument("Assembly requires an SM4 or SM5 profile matching the game stage");
	} catch (const std::exception &error) {
		ReportShaderDiagnostic(path, error.what(), L"assembly failed");
		return ReadResult::CompileError;
	}
	if (warnings.empty())
		CacheIfEnabled(options, file.Get(), fix.stem + L".bin", bytes);
	else {
		for (const auto &warning : warnings)
			DX12_LOG_TEXT("%S: %s\n", path.c_str(), warning.what());
		ReportShaderDiagnostic(path, warnings.front().what(), L"assembly warning");
	}
	ExportFixedBinaryIfEnabled(options, fix.stem, bytes);
	return ReadResult::Ready;
}
}

bool DX12ReadShaderFix(const DX12ShaderFixFile &fix, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::shared_ptr<const DX12FixedShader> &selected)
{
	if (fix.stem.empty())
		return true;
	WarnIfConflictingShaderFixExists(fix.stem);
	std::vector<unsigned char> bytes;
	bool failed = false;
	ReadResult result = ReadResult::Absent;
	for (const auto suffix : migoto::ShaderBinarySuffixes) {
		result = ReadBinary(fix.stem + suffix, bytes);
		if (result == ReadResult::Ready) {
			// When a cached .bin accompanies an SM6 .txt assembly file, validate its retail
			// signature and container interface before reusing it; tampered or incompatible
			// caches fall through and reassemble cleanly from .txt.
			if (!_wcsicmp(suffix, L".bin") &&
				GetFileAttributesW((fix.stem + L".txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
				std::string origModel;
				if (dx12_shader_parse::GetShaderModelFromBytes(original.pShaderBytecode, original.BytecodeLength, &origModel) &&
					origModel.size() >= 5 && origModel[3] >= '6') {
					const std::span<const uint8_t> origSpan(
						static_cast<const uint8_t *>(original.pShaderBytecode), original.BytecodeLength);
					const std::span<const uint8_t> cachedSpan(bytes.data(), bytes.size());
					const bool identical = bytes.size() == original.BytecodeLength &&
						!memcmp(bytes.data(), original.pShaderBytecode, bytes.size());
					if (!identical && !DX12ValidateCachedDxilReplacement(origSpan, cachedSpan,
							gConfiguredIniParamsRegister.load(std::memory_order_relaxed))) {
						bytes.clear();
						result = ReadResult::Absent;
						continue;
					}
				}
			}
			break;
		}
		failed |= result == ReadResult::Failed;
	}
	if (result != ReadResult::Ready) {
		const auto hlsl = CompileHlsl(fix, options, original, bytes);
		result = hlsl;
		if (hlsl != ReadResult::Ready)
			result = AssembleShader(fix, options, original, bytes);
		if (result != ReadResult::Ready) {
			if (hlsl == ReadResult::CompileError || result == ReadResult::CompileError)
				selected = fix.previous;
			return bool(selected) || !(failed || hlsl == ReadResult::Failed || result == ReadResult::Failed);
		}
	}
	if (bytes.size() != original.BytecodeLength || memcmp(bytes.data(), original.pShaderBytecode, bytes.size()))
		selected = std::make_shared<DX12FixedShader>(fix.hash, std::move(bytes));
	else
		selected = std::make_shared<DX12FixedShader>(fix.hash);
	return true;
}

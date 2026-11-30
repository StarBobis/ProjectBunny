#include "DX12ShaderFixFiles.h"
#include "DX12ModRuntimeInternal.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "../../common/FxcShaderCompiler.h"
#include "../../common/ShaderBinaryCache.h"
#include "../../common/StagedFile.h"
#include <io.h>
#include <wrl/wrappers/corewrappers.h>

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
	const Bunny::DX12CustomShaderBytecode &code)
{
	migoto::StagedFile staged;
	FILE *file = nullptr;
	if (staged.Open(&file, path, _wfopen_s, L"wbx") != 0)
		return false;
	const bool written = fwrite(code.data, 1, code.size, file) == code.size && fflush(file) == 0 &&
		SetFileTime(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), nullptr, nullptr, &stamp);
	if (fclose(file) != 0 || !written)
		return false;
	// An older compilation must not publish its selected model after F10.
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const bool published = generation == gReloadGeneration && staged.Replace(path) == ERROR_SUCCESS;
	ReleaseSRWLockShared(&gModLock);
	return published;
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
			code = Bunny::DX12CustomShaderCompile::CompileReplacementDxil(source, path, target.c_str(), diagnostics);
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
		DX12_LOG_TEXT("ShaderFixes compile failed: %S (%s): %s\n", path.c_str(), target.c_str(), diagnostics.c_str());
		auto warning = L"ShaderFixes compile failed: " + std::filesystem::path(path).filename().wstring();
		if (!diagnostics.empty()) {
			const auto firstLine = diagnostics.substr(0, diagnostics.find_first_of("\r\n"));
			warning += L" — " + migoto::DecodeShaderString(firstLine.c_str(), CP_UTF8);
		}
		DX12OverlayStatusState::SetWarning(warning.c_str());
		return ReadResult::CompileError;
	}
	const auto *first = static_cast<const unsigned char *>(code.data);
	bytes.assign(first, first + code.size);
	FILETIME stamp{};
	if (options.cacheShaders && GetFileTime(file.Get(), nullptr, nullptr, &stamp) &&
		!CacheShader(fix.stem + L"_replace.bin", stamp, options.generation, code))
		DX12_LOG_TEXT("ShaderFixes: could not publish cache for %S\n", path.c_str());
	return ReadResult::Ready;
}
}

bool DX12ReadShaderFix(const DX12ShaderFixFile &fix, const DX12ShaderFixOptions &options,
	const D3D12_SHADER_BYTECODE &original, std::shared_ptr<const DX12FixedShader> &selected)
{
	if (fix.stem.empty())
		return true;
	std::vector<unsigned char> bytes;
	bool failed = false;
	ReadResult result = ReadResult::Absent;
	for (const auto suffix : migoto::ShaderBinarySuffixes) {
		result = ReadBinary(fix.stem + suffix, bytes);
		if (result == ReadResult::Ready)
			break;
		failed |= result == ReadResult::Failed;
	}
	if (result != ReadResult::Ready)
		result = CompileHlsl(fix, options, original, bytes);
	if (result == ReadResult::CompileError) {
		selected = fix.previous;
		return bool(selected) || !failed;
	}
	if (result != ReadResult::Ready)
		return !failed && result != ReadResult::Failed;
	if (bytes.size() != original.BytecodeLength || memcmp(bytes.data(), original.pShaderBytecode, bytes.size()))
		selected = std::make_shared<DX12FixedShader>(fix.hash, std::move(bytes));
	return true;
}

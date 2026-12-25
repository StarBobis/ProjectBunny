#pragma once

// DX12CustomShaderCompile.h - runtime HLSL compilation for [CustomShaderX]
// stage files (phase 2.2).
//
// DX11 compiled mod UI shaders to DXBC with d3dcompiler; D3D12 pipelines only
// accept DXIL, so the same source needs a shader model 6 compiler. Two
// backends are tried in order:
//   1. DXC (dxcompiler.dll + dxil.dll) loaded dynamically, found through the
//      normal DLL search (game directory / PATH) - a self-consistent pair is
//      the most reliable SM6 path;
//   2. d3dcompiler_47 with a vs_6_0/... profile - works where dxil.dll is
//      discoverable (d3dcompiler delegates SM6 to it).
// Compilation stays lazy (first custom draw after (re)load), is cached on
// file path + last-write time and degrades to a logged no-op when no backend
// is available.

#include <Windows.h>
#include <d3dcompiler.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <Shlwapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Config/DX12Config.h"
#include "../../common/DxbcContainerValidation.h"

namespace Bunny {

// Owns compiled shader bytecode regardless of which compiler produced it
// (d3dcompiler hands out ID3DBlob, DXC hands out IDxcBlob). The PSO creator
// only needs the pointer/size pair; the owner keeps the buffer alive.
class DX12CustomShaderBytecode
{
public:
	const void *data = nullptr;
	size_t size = 0;
	IUnknown *owner = nullptr;

	DX12CustomShaderBytecode() = default;

	DX12CustomShaderBytecode(const DX12CustomShaderBytecode &) = delete;
	DX12CustomShaderBytecode &operator=(const DX12CustomShaderBytecode &) = delete;

	DX12CustomShaderBytecode(DX12CustomShaderBytecode &&other) noexcept
		: data(other.data), size(other.size), owner(other.owner)
	{
		other.data = nullptr;
		other.size = 0;
		other.owner = nullptr;
	}

	DX12CustomShaderBytecode &operator=(DX12CustomShaderBytecode &&other) noexcept
	{
		if (this != &other) {
			Release();
			data = other.data;
			size = other.size;
			owner = other.owner;
			other.data = nullptr;
			other.size = 0;
			other.owner = nullptr;
		}
		return *this;
	}

	~DX12CustomShaderBytecode()
	{
		Release();
	}

	explicit operator bool() const
	{
		return data != nullptr && size != 0;
	}

	// Duplicates the handle for cache storage / callers. Both share the same
	// underlying blob, whose lifetime is the longer of the two owners.
	DX12CustomShaderBytecode Duplicate() const
	{
		DX12CustomShaderBytecode copy;
		if (owner) {
			owner->AddRef();
			copy.owner = owner;
		}
		copy.data = data;
		copy.size = size;
		return copy;
	}

	static DX12CustomShaderBytecode FromD3DCompile(ID3DBlob *blob)
	{
		DX12CustomShaderBytecode bytecode;
		if (blob) {
			bytecode.data = blob->GetBufferPointer();
			bytecode.size = blob->GetBufferSize();
			bytecode.owner = blob; // ID3DBlob is an IUnknown; takes ownership
		}
		return bytecode;
	}

	static DX12CustomShaderBytecode FromDxc(IDxcBlob *blob)
	{
		DX12CustomShaderBytecode bytecode;
		if (blob) {
			bytecode.data = blob->GetBufferPointer();
			bytecode.size = blob->GetBufferSize();
			bytecode.owner = blob; // takes ownership
		}
		return bytecode;
	}

private:
	void Release()
	{
		if (owner) {
			owner->Release();
			owner = nullptr;
		}
		data = nullptr;
		size = 0;
	}
};

// Unicode-safe ID3DInclude handler for FXC custom shader compilation, matching
// DX11's MigotoIncludeHandler recursive_include semantics (mode > 0 resolves
// relative to the including file; mode <= 0 resolves relative to root shader dir).
class DX12CustomShaderFileInclude : public ID3DInclude
{
public:
	explicit DX12CustomShaderFileInclude(std::filesystem::path baseDirectory, int includeMode = 0)
		: mBaseDirectory(std::move(baseDirectory)), mIncludeMode(includeMode)
	{
	}

	HRESULT __stdcall Open(
		D3D_INCLUDE_TYPE includeType,
		LPCSTR pFileName,
		LPCVOID pParentData,
		LPCVOID *ppData,
		UINT *pBytes) override
	{
		if (!pFileName || !*pFileName || !ppData || !pBytes)
			return E_INVALIDARG;
		*ppData = nullptr;
		*pBytes = 0;

		std::wstring wideName = Utf8ToWide(pFileName, mIncludeMode == -1);
		if (wideName.empty())
			return E_FAIL;

		std::filesystem::path candidate(wideName);
		if (candidate.is_relative()) {
			if (mIncludeMode > 0) {
				std::filesystem::path searchDir = mBaseDirectory;
				if (includeType == D3D_INCLUDE_LOCAL && pParentData) {
					if (const auto it = mParentDirs.find(pParentData); it != mParentDirs.end())
						searchDir = it->second;
				}
				std::filesystem::path localPath = searchDir / candidate;
				if (std::filesystem::exists(localPath))
					candidate = std::move(localPath);
				else
					candidate = mBaseDirectory / candidate;
			} else {
				std::filesystem::path rootPath = mBaseDirectory / candidate;
				if (std::filesystem::exists(rootPath))
					candidate = std::move(rootPath);
				// Otherwise keep relative candidate (working-directory fallback matching FXC).
			}
		}

		FILE *file = _wfsopen(candidate.c_str(), L"rb", _SH_DENYNO);
		if (!file)
			return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
		fseek(file, 0, SEEK_END);
		const long fileSize = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (fileSize < 0) {
			fclose(file);
			return E_FAIL;
		}
		auto *buffer = new (std::nothrow) char[fileSize ? static_cast<size_t>(fileSize) : 1];
		if (!buffer) {
			fclose(file);
			return E_OUTOFMEMORY;
		}
		if (fileSize > 0) {
			const size_t read = fread(buffer, 1, static_cast<size_t>(fileSize), file);
			fclose(file);
			if (read != static_cast<size_t>(fileSize)) {
				delete[] buffer;
				return E_FAIL;
			}
		} else {
			fclose(file);
		}
		mParentDirs[buffer] = candidate.parent_path();
		*ppData = buffer;
		*pBytes = static_cast<UINT>(fileSize);
		return S_OK;
	}

	HRESULT __stdcall Close(LPCVOID pData) override
	{
		if (pData) {
			mParentDirs.erase(pData);
			delete[] static_cast<const char *>(pData);
		}
		return S_OK;
	}

private:
	static std::wstring Utf8ToWide(const char *text, bool allowAcpFallback)
	{
		if (!text || !*text)
			return L"";
		int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
		UINT cp = CP_UTF8;
		if (len <= 0 && allowAcpFallback) {
			cp = CP_ACP;
			len = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
		}
		if (len <= 0)
			return L"";
		std::wstring out(static_cast<size_t>(len - 1), L'\0');
		MultiByteToWideChar(cp, 0, text, -1, &out[0], len);
		return out;
	}

	std::filesystem::path mBaseDirectory;
	int mIncludeMode = 0;
	std::unordered_map<LPCVOID, std::filesystem::path> mParentDirs;
};

// IDxcIncludeHandler mirroring DX11 recursive_include semantics for SM6 DXC.
class DX12CustomShaderDxcIncludeHandler : public IDxcIncludeHandler
{
public:
	DX12CustomShaderDxcIncludeHandler(IDxcUtils *utils, std::filesystem::path baseDirectory, int includeMode)
		: mUtils(utils),
		  mBaseDirectory(std::move(baseDirectory).lexically_normal()),
		  mIncludeMode(includeMode)
	{
		if (mUtils)
			mUtils->AddRef();
	}

	~DX12CustomShaderDxcIncludeHandler()
	{
		if (mUtils)
			mUtils->Release();
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
	{
		if (!ppvObject)
			return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IDxcIncludeHandler)) {
			*ppvObject = static_cast<IDxcIncludeHandler *>(this);
			AddRef();
			return S_OK;
		}
		*ppvObject = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return mRefCount.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG count = mRefCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (count == 0)
			delete this;
		return count;
	}

	HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR pFilename, IDxcBlob **ppIncludeSource) override
	{
		if (!pFilename || !*pFilename || !ppIncludeSource || !mUtils)
			return E_INVALIDARG;
		*ppIncludeSource = nullptr;

		std::filesystem::path requested = std::filesystem::path(pFilename).lexically_normal();
		std::filesystem::path resolved = requested;

		if (mIncludeMode <= 0 && !mBaseDirectory.empty()) {
			const std::filesystem::path reqDir = requested.parent_path().lexically_normal();
			const std::wstring normDir = NormalizeKey(reqDir);
			// When DXC resolves a bare #include from a previously included subdirectory,
			// redirect to the root shader directory to match recursive_include=0.
			if (!normDir.empty() && mIncludedSubdirs.contains(normDir)) {
				std::filesystem::path rootCandidate = (mBaseDirectory / requested.filename()).lexically_normal();
				std::error_code ec;
				if (std::filesystem::is_regular_file(rootCandidate, ec))
					resolved = std::move(rootCandidate);
			}
		}

		std::error_code ec;
		if (!std::filesystem::is_regular_file(resolved, ec) && !mBaseDirectory.empty()) {
			std::filesystem::path fallback = (mBaseDirectory / requested.filename()).lexically_normal();
			if (std::filesystem::is_regular_file(fallback, ec))
				resolved = std::move(fallback);
		}
		if (!std::filesystem::is_regular_file(resolved, ec))
			return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);

		const std::filesystem::path resolvedDir = resolved.parent_path().lexically_normal();
		const std::wstring dirKey = NormalizeKey(resolvedDir);
		const std::wstring baseKey = NormalizeKey(mBaseDirectory);
		if (!dirKey.empty() && dirKey != baseKey)
			mIncludedSubdirs.insert(dirKey);

		Microsoft::WRL::ComPtr<IDxcBlobEncoding> encoding;
		const HRESULT hr = mUtils->LoadFile(resolved.c_str(), nullptr, &encoding);
		if (FAILED(hr) || !encoding)
			return FAILED(hr) ? hr : E_FAIL;
		*ppIncludeSource = encoding.Detach();
		return S_OK;
	}

private:
	static std::wstring NormalizeKey(const std::filesystem::path &path)
	{
		std::wstring s = path.wstring();
		for (wchar_t &c : s) {
			if (c == L'/')
				c = L'\\';
			else if (c >= L'A' && c <= L'Z')
				c = static_cast<wchar_t>(c - L'A' + L'a');
		}
		while (s.size() > 1 && s.back() == L'\\' && s[s.size() - 2] != L':')
			s.pop_back();
		return s;
	}

	IDxcUtils *mUtils = nullptr;
	std::filesystem::path mBaseDirectory;
	int mIncludeMode = 0;
	std::unordered_set<std::wstring> mIncludedSubdirs;
	std::atomic<ULONG> mRefCount{ 1 };
};

struct DX12ReflectedStreamOutput
{
	std::vector<std::string> semanticNames;
	std::vector<D3D12_SO_DECLARATION_ENTRY> entries;
	std::array<UINT, 4> strides{};
	UINT numStrides = 0;
	UINT rasterizedStream = 0;

	D3D12_STREAM_OUTPUT_DESC Desc() const
	{
		D3D12_STREAM_OUTPUT_DESC desc{};
		desc.pSODeclaration = entries.empty() ? nullptr : entries.data();
		desc.NumEntries = static_cast<UINT>(entries.size());
		desc.pBufferStrides = numStrides ? strides.data() : nullptr;
		desc.NumStrides = numStrides;
		desc.RasterizedStream = rasterizedStream;
		return desc;
	}
};

struct DX12ReflectedInputLayout
{
	std::vector<std::string> semanticNames;
	std::vector<D3D12_INPUT_ELEMENT_DESC> elements;

	D3D12_INPUT_LAYOUT_DESC Desc() const
	{
		return { elements.empty() ? nullptr : elements.data(), static_cast<UINT>(elements.size()) };
	}
};

class DX12CustomShaderCompile
{
public:
	// Stage indices match DX12CustomShaderElementSpec stage ordering
	// (vs, hs, ds, gs, ps, cs).
	static const char *ProfileForStage(size_t stage)
	{
		static const char *const kProfiles[] = {
			"vs_6_0", "hs_6_0", "ds_6_0", "gs_6_0", "ps_6_0", "cs_6_0"
		};
		return stage < 6 ? kProfiles[stage] : "";
	}

	static const char *ProfileForStageModel5(size_t stage)
	{
		static const char *const kProfiles[] = {
			"vs_5_0", "hs_5_0", "ds_5_0", "gs_5_0", "ps_5_0", "cs_5_0"
		};
		return stage < 6 ? kProfiles[stage] : "";
	}

	// Returns true when the file begins with a DXBC/DXIL container header.
	// Used to distinguish precompiled shader binaries from HLSL text files
	// regardless of filename extension (.hlsl/.txt/.fx/.cso/.bin).
	static bool IsCompiledShaderBinaryFile(const std::wstring &path)
	{
		if (path.empty())
			return false;
		FILE *file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
		if (!file)
			return false;
		unsigned char header[4]{};
		const size_t read = fread(header, 1, sizeof(header), file);
		fseek(file, 0, SEEK_END);
		const long fileSize = ftell(file);
		fclose(file);
		return read == 4 && fileSize >= 32 &&
			header[0] == 'D' && header[1] == 'X' && header[2] == 'B' && header[3] == 'C';
	}

	static DX12CustomShaderBytecode ReadBinaryShaderFile(const std::wstring &path)
	{
		if (path.empty())
			return DX12CustomShaderBytecode();
		FILE *file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
		if (!file)
			return DX12CustomShaderBytecode();
		fseek(file, 0, SEEK_END);
		const long size = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (size < 32) {
			fclose(file);
			return DX12CustomShaderBytecode();
		}
		ID3DBlob *blob = nullptr;
		if (FAILED(D3DCreateBlob(static_cast<SIZE_T>(size), &blob)) || !blob) {
			fclose(file);
			return DX12CustomShaderBytecode();
		}
		const size_t read = fread(blob->GetBufferPointer(), 1, static_cast<size_t>(size), file);
		fclose(file);
		if (read != static_cast<size_t>(size) ||
			!migoto::IsValidDxbcContainer(blob->GetBufferPointer(), static_cast<size_t>(size))) {
			blob->Release();
			return DX12CustomShaderBytecode();
		}
		return DX12CustomShaderBytecode::FromD3DCompile(blob);
	}

	static bool IsDxilContainer(const void *bytes, SIZE_T size)
	{
		if (!bytes || size < 32)
			return false;
		const auto *p = static_cast<const unsigned char *>(bytes);
		if (p[0] != 'D' || p[1] != 'X' || p[2] != 'B' || p[3] != 'C')
			return false;
		UINT chunkCount = 0;
		std::memcpy(&chunkCount, p + 28, sizeof(chunkCount));
		if (chunkCount > 256 || 32 + static_cast<SIZE_T>(chunkCount) * 4 > size)
			return false;
		for (UINT i = 0; i < chunkCount; ++i) {
			UINT offset = 0;
			std::memcpy(&offset, p + 32 + static_cast<SIZE_T>(i) * 4, sizeof(offset));
			if (offset <= size - 8 &&
				p[offset] == 'D' && p[offset + 1] == 'X' && p[offset + 2] == 'I' && p[offset + 3] == 'L')
				return true;
		}
		return false;
	}

	static HRESULT Reflect(const void *bytes, SIZE_T size, ID3D12ShaderReflection **result)
	{
		if (!bytes || !size || !result)
			return E_INVALIDARG;
		*result = nullptr;
		const HRESULT legacy = D3DReflect(bytes, size, IID_PPV_ARGS(result));
		if (SUCCEEDED(legacy) || size > UINT_MAX || !EnsureDxcLoaded())
			return legacy;
		Microsoft::WRL::ComPtr<IDxcBlobEncoding> blob;
		Microsoft::WRL::ComPtr<IDxcContainerReflection> container;
		HRESULT hr = sUtils->CreateBlob(bytes, static_cast<UINT32>(size), DXC_CP_ACP, &blob);
		if (SUCCEEDED(hr))
			hr = sCreateInstance(CLSID_DxcContainerReflection, IID_PPV_ARGS(&container));
		if (SUCCEEDED(hr))
			hr = container->Load(blob.Get());
		UINT32 part = 0;
		if (SUCCEEDED(hr))
			hr = container->FindFirstPartKind(DXC_PART_DXIL, &part);
		return SUCCEEDED(hr) ? container->GetPartReflection(part, IID_PPV_ARGS(result)) : hr;
	}

	static const char *DefineForStage(size_t stage)
	{
		static const char *const kDefines[] = {
			"VERTEX_SHADER", "HULL_SHADER", "DOMAIN_SHADER",
			"GEOMETRY_SHADER", "PIXEL_SHADER", "COMPUTE_SHADER"
		};
		return stage < 6 ? kDefines[stage] : "";
	}

	// Resolves the raw stage file value the way DX11 does: absolute paths
	// stay put, relative paths are tried against the ini directory first and
	// then the loader root (config dir / working directory). Empty result
	// means no candidate existed.
	static void SetFallbackRootDir(const std::wstring &dir)
	{
		std::lock_guard<std::mutex> lock(FallbackRootMutex());
		FallbackRootStorage() = dir;
	}

	static std::wstring GetFallbackRootDir()
	{
		std::lock_guard<std::mutex> lock(FallbackRootMutex());
		return FallbackRootStorage();
	}

	static std::wstring ModuleDirectory()
	{
		HMODULE mod = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&ResolveStageFilePath), &mod) || !mod)
			return L"";
		wchar_t buf[MAX_PATH * 4]{};
		const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
		if (len == 0 || len >= std::size(buf))
			return L"";
		std::filesystem::path p(buf);
		return p.has_parent_path() ? p.parent_path().wstring() : L"";
	}

	static std::wstring ResolveStageFilePath(
		const std::wstring &rawValue,
		const std::wstring &iniDir,
		const std::wstring &fallbackRoot)
	{
		std::wstring value = IniDocumentText::Trim(rawValue);
		if (value.empty())
			return L"";

		std::vector<std::wstring> candidates;
		if (IsAbsolutePath(value))
			candidates.push_back(value);
		else {
			const auto pushUnique = [&](const std::wstring &base) {
				if (base.empty())
					return;
				std::wstring joined = JoinPath(base, value);
				for (const auto &c : candidates) {
					if (!_wcsicmp(c.c_str(), joined.c_str()))
						return;
				}
				candidates.push_back(std::move(joined));
			};
			pushUnique(iniDir);
			pushUnique(fallbackRoot);
			pushUnique(GetFallbackRootDir());
			pushUnique(ModuleDirectory());
			candidates.push_back(value);
		}
		for (const std::wstring &candidate : candidates) {
			if (PathFileExistsW(candidate.c_str()))
				return candidate;
		}
		return L"";
	}

private:
	static std::mutex &FallbackRootMutex()
	{
		static std::mutex m;
		return m;
	}

	static std::wstring &FallbackRootStorage()
	{
		static std::wstring root;
		return root;
	}

public:

	// Compiles one stage file with an explicit shader model (5 = FXC SM5, 6 = DXC SM6).
	static DX12CustomShaderBytecode CompileStageWithModel(
		const std::wstring &absolutePath,
		size_t stage,
		unsigned majorModel,
		std::wstring *errorText,
		std::optional<uint32_t> compileFlags = std::nullopt)
	{
		if (majorModel != 5)
			return CompileStage(absolutePath, stage, errorText, compileFlags);
		if (absolutePath.empty() || stage >= 6) {
			SetError(errorText, L"empty shader path or invalid stage");
			return DX12CustomShaderBytecode();
		}
		if (IsCompiledShaderBinaryFile(absolutePath)) {
			DX12CustomShaderBytecode binary = ReadBinaryShaderFile(absolutePath);
			if (!binary)
				SetError(errorText, L"unable to read compiled shader binary: " + absolutePath);
			return binary;
		}
		const char *profile = ProfileForStageModel5(stage);
		const char *define = DefineForStage(stage);
		const int includeMode = gIncludeMode.load(std::memory_order_acquire);
		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			CacheEntry *entry = LookupCacheLocked(absolutePath, profile, compileFlags, includeMode);
			if (entry) {
				if (entry->bytecode && *entry->bytecode)
					return entry->bytecode->Duplicate();
				SetError(errorText, L"cached compile failure for " + absolutePath);
				return DX12CustomShaderBytecode();
			}
		}
		const std::wstring diskCachePath = DiskCachePath(absolutePath, profile, compileFlags);
		if (DX12CustomShaderBytecode cached = TryLoadDiskCache(absolutePath, diskCachePath)) {
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, cached.Duplicate());
			return cached;
		}
		std::string source;
		if (!ReadUtf8File(absolutePath, &source)) {
			SetError(errorText, L"unable to read shader file: " + absolutePath);
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, DX12CustomShaderBytecode());
			return DX12CustomShaderBytecode();
		}
		std::string diag;
		DX12CustomShaderBytecode bytecode = CompileWithD3DCompiler(source, define, profile, compileFlags, &absolutePath, &diag, includeMode);
		if (bytecode)
			SaveDiskCache(absolutePath, diskCachePath, bytecode);
		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, bytecode ? bytecode.Duplicate() : DX12CustomShaderBytecode());
		}
		if (!bytecode) {
			if (!diag.empty())
				SetError(errorText, WideFromAscii(diag.c_str()));
			else
				SetError(errorText, L"FXC compile failed for " + WideFromAscii(profile));
		}
		return bytecode;
	}

	static DXGI_FORMAT SignatureParameterFormat(const D3D12_SIGNATURE_PARAMETER_DESC &param)
	{
		const BYTE mask = param.Mask;
		unsigned count = 0;
		for (unsigned b = 0; b < 4; ++b)
			if (mask & (1u << b))
				++count;
		switch (param.ComponentType) {
		case D3D_REGISTER_COMPONENT_UINT32:
			switch (count) {
			case 1: return DXGI_FORMAT_R32_UINT;
			case 2: return DXGI_FORMAT_R32G32_UINT;
			case 3: return DXGI_FORMAT_R32G32B32_UINT;
			default: return DXGI_FORMAT_R32G32B32A32_UINT;
			}
		case D3D_REGISTER_COMPONENT_SINT32:
			switch (count) {
			case 1: return DXGI_FORMAT_R32_SINT;
			case 2: return DXGI_FORMAT_R32G32_SINT;
			case 3: return DXGI_FORMAT_R32G32B32_SINT;
			default: return DXGI_FORMAT_R32G32B32A32_SINT;
			}
		case D3D_REGISTER_COMPONENT_FLOAT32:
		default:
			switch (count) {
			case 1: return DXGI_FORMAT_R32_FLOAT;
			case 2: return DXGI_FORMAT_R32G32_FLOAT;
			case 3: return DXGI_FORMAT_R32G32B32_FLOAT;
			default: return DXGI_FORMAT_R32G32B32A32_FLOAT;
			}
		}
	}

	static bool ReflectInputLayout(const void *vsBytes, SIZE_T vsSize, DX12ReflectedInputLayout &out)
	{
		out = {};
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		if (!vsBytes || !vsSize || FAILED(Reflect(vsBytes, vsSize, &reflection)) || FAILED(reflection->GetDesc(&desc)))
			return false;
		out.semanticNames.reserve(desc.InputParameters);
		out.elements.reserve(desc.InputParameters);
		for (UINT i = 0; i < desc.InputParameters; ++i) {
			D3D12_SIGNATURE_PARAMETER_DESC param{};
			if (FAILED(reflection->GetInputParameterDesc(i, &param)) || !param.SemanticName)
				continue;
			if (!_strnicmp(param.SemanticName, "SV_", 3))
				continue;
			out.semanticNames.emplace_back(param.SemanticName);
			D3D12_INPUT_ELEMENT_DESC elem{};
			elem.SemanticName = nullptr;
			elem.SemanticIndex = param.SemanticIndex;
			elem.Format = SignatureParameterFormat(param);
			elem.InputSlot = 0;
			elem.AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
			elem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
			elem.InstanceDataStepRate = 0;
			out.elements.push_back(elem);
		}
		for (size_t i = 0; i < out.elements.size(); ++i)
			out.elements[i].SemanticName = out.semanticNames[i].c_str();
		return true;
	}

	static bool ReflectStreamOutput(const void *bytes, SIZE_T size, const std::wstring &explicitDecl,
		bool disableRasterizer, DX12ReflectedStreamOutput &out,
		const UINT *explicitStrides = nullptr, UINT explicitStrideCount = 0,
		std::optional<UINT> explicitRasterizedStream = std::nullopt)
	{
		out = {};
		out.rasterizedStream = explicitRasterizedStream.has_value() ?
			*explicitRasterizedStream :
			(disableRasterizer ? D3D12_SO_NO_RASTERIZED_STREAM : 0u);
		auto applyExplicitStrides = [&]() {
			if (explicitStrides && explicitStrideCount > 0) {
				const UINT count = (std::min)(explicitStrideCount, 4u);
				out.numStrides = (std::max)(out.numStrides, count);
				for (UINT i = 0; i < count; ++i) {
					if (explicitStrides[i] > 0 || out.strides[i] == 0)
						out.strides[i] = explicitStrides[i];
				}
			}
		};
		if (!explicitDecl.empty()) {
			size_t pos = 0;
			while (pos < explicitDecl.size()) {
				size_t semi = explicitDecl.find(L';', pos);
				std::wstring item = IniDocumentText::Trim(
					semi == std::wstring::npos ? explicitDecl.substr(pos) : explicitDecl.substr(pos, semi - pos));
				pos = semi == std::wstring::npos ? explicitDecl.size() : semi + 1;
				if (item.empty())
					continue;
				UINT slot = 0;
				const size_t colon = item.find(L':');
				if (colon != std::wstring::npos) {
					slot = static_cast<UINT>(std::wcstoul(item.substr(0, colon).c_str(), nullptr, 10));
					if (slot >= 4)
						return false;
					item = IniDocumentText::Trim(item.substr(colon + 1));
				}
				BYTE startComponent = 0;
				BYTE componentCount = 4;
				const size_t dot = item.find(L'.');
				if (dot != std::wstring::npos) {
					const std::wstring mask = item.substr(dot + 1);
					item = IniDocumentText::Trim(item.substr(0, dot));
					if (!mask.empty()) {
						auto compIdx = [](wchar_t c) -> int {
							switch (c) {
							case L'x': case L'X': case L'r': case L'R': return 0;
							case L'y': case L'Y': case L'g': case L'G': return 1;
							case L'z': case L'Z': case L'b': case L'B': return 2;
							case L'w': case L'W': case L'a': case L'A': return 3;
							default: return -1;
							}
						};
						const int first = compIdx(mask[0]);
						if (first < 0 || mask.size() > 4)
							return false;
						startComponent = static_cast<BYTE>(first);
						componentCount = static_cast<BYTE>(mask.size());
					}
				}
				UINT semanticIndex = 0;
				size_t nameEnd = item.size();
				while (nameEnd > 0 && item[nameEnd - 1] >= L'0' && item[nameEnd - 1] <= L'9')
					--nameEnd;
				if (nameEnd < item.size()) {
					semanticIndex = static_cast<UINT>(std::wcstoul(item.substr(nameEnd).c_str(), nullptr, 10));
					item.resize(nameEnd);
				}
				if (item.empty())
					return false;
				std::string asciiName;
				asciiName.reserve(item.size());
				for (wchar_t ch : item)
					asciiName.push_back(static_cast<char>(ch & 0x7F));
				out.semanticNames.push_back(std::move(asciiName));
				D3D12_SO_DECLARATION_ENTRY entry{};
				entry.Stream = 0;
				entry.SemanticIndex = semanticIndex;
				entry.StartComponent = startComponent;
				entry.ComponentCount = componentCount;
				entry.OutputSlot = static_cast<BYTE>(slot);
				out.entries.push_back(entry);
				out.strides[slot] += static_cast<UINT>(componentCount) * 4u;
				out.numStrides = (std::max)(out.numStrides, slot + 1u);
			}
			for (size_t i = 0; i < out.entries.size(); ++i)
				out.entries[i].SemanticName = out.semanticNames[i].c_str();
			applyExplicitStrides();
			return !out.entries.empty();
		}

		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		if (!bytes || !size || FAILED(Reflect(bytes, size, &reflection)) || FAILED(reflection->GetDesc(&desc)))
			return false;
		out.semanticNames.reserve(desc.OutputParameters);
		out.entries.reserve(desc.OutputParameters);
		for (UINT i = 0; i < desc.OutputParameters; ++i) {
			D3D12_SIGNATURE_PARAMETER_DESC param{};
			if (FAILED(reflection->GetOutputParameterDesc(i, &param)) || !param.SemanticName)
				continue;
			if (!_strnicmp(param.SemanticName, "SV_", 3) && _stricmp(param.SemanticName, "SV_Position") != 0)
				continue;
			BYTE startComp = 0;
			BYTE compCount = 0;
			bool seen = false;
			for (BYTE b = 0; b < 4; ++b) {
				if (param.Mask & (1u << b)) {
					if (!seen) {
						startComp = b;
						seen = true;
					}
					++compCount;
				}
			}
			if (!compCount)
				continue;
			out.semanticNames.emplace_back(param.SemanticName);
			D3D12_SO_DECLARATION_ENTRY entry{};
			entry.Stream = param.Stream;
			entry.SemanticIndex = param.SemanticIndex;
			entry.StartComponent = startComp;
			entry.ComponentCount = compCount;
			entry.OutputSlot = 0;
			out.entries.push_back(entry);
			out.strides[0] += static_cast<UINT>(compCount) * 4u;
			out.numStrides = 1;
		}
		for (size_t i = 0; i < out.entries.size(); ++i)
			out.entries[i].SemanticName = out.semanticNames[i].c_str();
		applyExplicitStrides();
		return !out.entries.empty();
	}

	// Compiles one stage file. Returns empty bytecode (with errorText set)
	// when no backend could compile it.
	static DX12CustomShaderBytecode CompileStage(
		const std::wstring &absolutePath,
		size_t stage,
		std::wstring *errorText,
		std::optional<uint32_t> compileFlags = std::nullopt)
	{
		if (absolutePath.empty() || stage >= 6) {
			SetError(errorText, L"empty shader path or invalid stage");
			return DX12CustomShaderBytecode();
		}
		if (IsCompiledShaderBinaryFile(absolutePath)) {
			DX12CustomShaderBytecode binary = ReadBinaryShaderFile(absolutePath);
			if (!binary)
				SetError(errorText, L"unable to read compiled shader binary: " + absolutePath);
			return binary;
		}
		const char *profile = ProfileForStage(stage);
		const char *define = DefineForStage(stage);
		const int includeMode = gIncludeMode.load(std::memory_order_acquire);

		// Cached entry: file time checked so edits hot-reload with the ini.
		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			CacheEntry *entry = LookupCacheLocked(absolutePath, profile, compileFlags, includeMode);
			if (entry) {
				if (entry->bytecode && *entry->bytecode)
					return entry->bytecode->Duplicate();
				// Negative entry: this exact source already failed (no
				// backend or compile error). Without this, a mod with a
				// custom element would pay two file reads and two compiler
				// attempts per element per frame forever.
				SetError(errorText,
					L"cached compile failure for " + absolutePath);
				return DX12CustomShaderBytecode();
			}
		}

		const std::wstring diskCachePath = DiskCachePath(absolutePath, profile, compileFlags);
		if (DX12CustomShaderBytecode cached = TryLoadDiskCache(absolutePath, diskCachePath)) {
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, cached.Duplicate());
			return cached;
		}

		std::string source;
		if (!ReadUtf8File(absolutePath, &source)) {
			SetError(errorText, L"unable to read shader file: " + absolutePath);
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, DX12CustomShaderBytecode());
			return DX12CustomShaderBytecode();
		}

		// Backend 1: DXC - a self-consistent dxcompiler/dxil pair is the most
		// reliable SM6 path (d3dcompiler_47 picking up a foreign dxil.dll
		// from the search path is a known crash source). Pass &absolutePath
		// so relative #include directives resolve against the shader's folder.
		std::string diag;
		DX12CustomShaderBytecode bytecode =
			CompileWithDxc(source, define, profile, &absolutePath, &diag, compileFlags, includeMode);

		// Backend 2: d3dcompiler with an SM6 profile (works where dxil.dll
		// is discoverable next to the game/mod binaries).
		if (!bytecode)
			bytecode = CompileWithD3DCompiler(source, define, profile, compileFlags, &absolutePath, diag.empty() ? &diag : nullptr, includeMode);

		// Backend 3: SM5 FXC fallback when no SM6 compiler (dxcompiler.dll/dxil.dll)
		// is available on this machine — D3D12 natively accepts SM5.0 DXBC bytecode.
		bool usedSm5Fallback = false;
		if (!bytecode && !EnsureDxcLoaded()) {
			std::string fxcDiag;
			const char *sm5Profile = ProfileForStageModel5(stage);
			const std::wstring sm5DiskCache = DiskCachePath(absolutePath, sm5Profile, compileFlags);
			bytecode = TryLoadDiskCache(absolutePath, sm5DiskCache);
			if (!bytecode) {
				bytecode = CompileWithD3DCompiler(source, define, sm5Profile, compileFlags, &absolutePath, &fxcDiag, includeMode);
				if (bytecode)
					SaveDiskCache(absolutePath, sm5DiskCache, bytecode);
			}
			if (bytecode) {
				usedSm5Fallback = true;
			} else if (!fxcDiag.empty()) {
				diag = std::move(fxcDiag);
			}
		}

		if (!bytecode) {
			if (!diag.empty()) {
				SetError(errorText, WideFromAscii(diag.c_str()));
			} else {
				SetError(errorText,
					L"no SM6 compiler for " + WideFromAscii(profile) +
					L" (d3dcompiler needs dxil.dll, dxcompiler.dll not found)");
			}
			// Cache the failure: the backend set does not change within a
			// process, and reload clears the cache for shader edits.
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, DX12CustomShaderBytecode());
			return DX12CustomShaderBytecode();
		}

		if (!usedSm5Fallback)
			SaveDiskCache(absolutePath, diskCachePath, bytecode);
		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, profile, compileFlags, includeMode, bytecode.Duplicate());
		}
		return bytecode;
	}

	// ShaderFixes uses the game's profile and supplies its own cache policy.
	static DX12CustomShaderBytecode CompileReplacementDxil(const std::string &source, const std::wstring &path,
		const char *profile, std::string &diagnostics, int includeMode = 0)
	{
		return CompileWithDxc(source, nullptr, profile, &path, &diagnostics, std::nullopt, includeMode);
	}

	// Adapts a custom HLSL Pixel Shader's input signature to match an upstream
	// caller stage's (VS/DS/GS) output register assignment and component mask
	// (e.g. when a game has some VS variants outputting TEXCOORD0 at register 0
	// and other VS variants outputting SV_Position at register 0 and TEXCOORD0
	// at register 1 with xy or xyzw mask). Cached by (path, profile + VS prefix
	// signature, compileFlags).
	static DX12CustomShaderBytecode CompilePsAdaptedToUpstreamStage(
		const std::wstring &absolutePath,
		const void *compiledPsBytes,
		SIZE_T compiledPsSize,
		const void *upstreamBytes,
		SIZE_T upstreamSize,
		unsigned majorModel,
		std::wstring *errorText,
		std::optional<uint32_t> compileFlags = std::nullopt,
		bool *outNeedsAdaptation = nullptr)
	{
		if (outNeedsAdaptation)
			*outNeedsAdaptation = false;
		if (absolutePath.empty() || !compiledPsBytes || !compiledPsSize || !upstreamBytes || !upstreamSize)
			return DX12CustomShaderBytecode();

		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> psRefl, upRefl;
		D3D12_SHADER_DESC psDesc{}, upDesc{};
		if (FAILED(Reflect(compiledPsBytes, compiledPsSize, &psRefl)) || FAILED(psRefl->GetDesc(&psDesc)) ||
			FAILED(Reflect(upstreamBytes, upstreamSize, &upRefl)) || FAILED(upRefl->GetDesc(&upDesc)))
			return DX12CustomShaderBytecode();

		if (psDesc.InputParameters == 0 || psDesc.OutputParameters > 1)
			return DX12CustomShaderBytecode();

		auto popMask = [](BYTE mask) -> unsigned {
			unsigned c = 0;
			for (unsigned b = 0; b < 4; ++b)
				if (mask & (1u << b))
					++c;
			return c ? c : 4u;
		};
		auto firstMaskBit = [](BYTE mask) -> unsigned {
			for (unsigned b = 0; b < 4; ++b)
				if (mask & (1u << b))
					return b;
			return 0u;
		};
		auto scalarType = [](D3D_REGISTER_COMPONENT_TYPE t) -> const char * {
			switch (t) {
			case D3D_REGISTER_COMPONENT_UINT32: return "uint";
			case D3D_REGISTER_COMPONENT_SINT32: return "int";
			default: return "float";
			}
		};
		auto vecType = [&](D3D_REGISTER_COMPONENT_TYPE t, unsigned comps) -> std::string {
			std::string s = scalarType(t);
			if (comps > 1)
				s += std::to_string((std::min)(comps, 4u));
			return s;
		};

		std::string retType = "void";
		std::string retSemantic;
		bool hasReturn = false;
		if (psDesc.OutputParameters == 1) {
			D3D12_SIGNATURE_PARAMETER_DESC outParam{};
			if (FAILED(psRefl->GetOutputParameterDesc(0, &outParam)) || !outParam.SemanticName)
				return DX12CustomShaderBytecode();
			const unsigned outComps = popMask(outParam.Mask);
			if (outParam.SystemValueType == D3D_NAME_DEPTH || !_stricmp(outParam.SemanticName, "SV_Depth")) {
				retType = "float";
				retSemantic = " : SV_Depth";
			} else if (outParam.SystemValueType == D3D_NAME_TARGET || !_stricmp(outParam.SemanticName, "SV_Target")) {
				retType = vecType(outParam.ComponentType, outComps);
				retSemantic = " : SV_Target" + std::to_string(outParam.SemanticIndex);
			} else {
				return DX12CustomShaderBytecode();
			}
			hasReturn = true;
		}

		std::vector<UpstreamSignatureElement> upElems;
		upElems.reserve(upDesc.OutputParameters);
		for (UINT i = 0; i < upDesc.OutputParameters; ++i) {
			D3D12_SIGNATURE_PARAMETER_DESC p{};
			if (FAILED(upRefl->GetOutputParameterDesc(i, &p)) || !p.SemanticName || p.Register == UINT_MAX || p.Mask == 0)
				continue;
			upElems.push_back(UpstreamSignatureElement{ p.SemanticName, p.SemanticIndex, p.Register, p.SystemValueType, p.ComponentType, p.Mask });
		}
		if (upElems.empty())
			return DX12CustomShaderBytecode();

		std::vector<PixelInputBinding> psNeeds;
		psNeeds.reserve(psDesc.InputParameters);
		UINT maxUpReg = 0;
		bool anyDiff = false;
		for (UINT i = 0; i < psDesc.InputParameters; ++i) {
			D3D12_SIGNATURE_PARAMETER_DESC p{};
			if (FAILED(psRefl->GetInputParameterDesc(i, &p)) || !p.SemanticName || p.Register == UINT_MAX)
				return DX12CustomShaderBytecode();
			size_t matched = SIZE_MAX;
			for (size_t u = 0; u < upElems.size(); ++u) {
				const auto &ue = upElems[u];
				const bool posMatch = p.SystemValueType == D3D_NAME_POSITION && ue.sysVal == D3D_NAME_POSITION &&
					p.SemanticIndex == ue.semanticIndex;
				const bool nameMatch = !_stricmp(p.SemanticName, ue.semanticName.c_str()) &&
					p.SemanticIndex == ue.semanticIndex;
				if (posMatch || nameMatch) {
					matched = u;
					break;
				}
			}
			if (matched == SIZE_MAX)
				return DX12CustomShaderBytecode();
			const auto &ue = upElems[matched];
			if (ue.reg != p.Register || (p.Mask & ~ue.mask) != 0 || ue.compType != p.ComponentType)
				anyDiff = true;
			maxUpReg = (std::max)(maxUpReg, ue.reg);
			psNeeds.push_back(PixelInputBinding{ matched, p.ComponentType, popMask(p.Mask) });
		}
		if (!anyDiff)
			return DX12CustomShaderBytecode();
		if (outNeedsAdaptation)
			*outNeedsAdaptation = true;

		std::vector<size_t> prefixOrder;
		for (size_t u = 0; u < upElems.size(); ++u) {
			if (upElems[u].reg <= maxUpReg)
				prefixOrder.push_back(u);
		}
		std::sort(prefixOrder.begin(), prefixOrder.end(), [&](size_t a, size_t b) {
			if (upElems[a].reg != upElems[b].reg)
				return upElems[a].reg < upElems[b].reg;
			return firstMaskBit(upElems[a].mask) < firstMaskBit(upElems[b].mask);
		});

		const char *baseProfile = majorModel == 5 ? ProfileForStageModel5(4) : ProfileForStage(4);
		const char *define = DefineForStage(4);
		std::string cacheProfile = std::string(baseProfile) + "|vs_adapt:" + retType + retSemantic;
		for (size_t ord = 0; ord < prefixOrder.size(); ++ord) {
			const auto &ue = upElems[prefixOrder[ord]];
			cacheProfile += "|" + std::to_string(ue.reg) + ":" + ue.semanticName +
				std::to_string(ue.semanticIndex) + ":" + std::to_string(static_cast<int>(ue.compType)) +
				":" + std::to_string(static_cast<unsigned>(ue.mask));
		}
		for (const auto &need : psNeeds)
			cacheProfile += "|n:" + std::to_string(need.upIdx) + ":" + std::to_string(need.comps);

		const int includeMode = gIncludeMode.load(std::memory_order_acquire);
		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			CacheEntry *entry = LookupCacheLocked(absolutePath, cacheProfile.c_str(), compileFlags, includeMode);
			if (entry) {
				if (entry->bytecode && *entry->bytecode)
					return entry->bytecode->Duplicate();
				return DX12CustomShaderBytecode();
			}
		}

		std::string origSource;
		if (!ReadUtf8File(absolutePath, &origSource))
			return DX12CustomShaderBytecode();

		std::unordered_map<size_t, size_t> upToField;
		std::string wrapper = "#define main _pb_orig_ps_main\n";
		wrapper += origSource;
		wrapper += "\n#undef main\nstruct _PB_UPSTREAM_OUT {\n";
		for (size_t ord = 0; ord < prefixOrder.size(); ++ord) {
			const size_t uIdx = prefixOrder[ord];
			upToField[uIdx] = ord;
			const auto &ue = upElems[uIdx];
			const unsigned comps = popMask(ue.mask);
			if (ue.compType != D3D_REGISTER_COMPONENT_FLOAT32 && ue.sysVal != D3D_NAME_POSITION)
				wrapper += "    nointerpolation ";
			else
				wrapper += "    ";
			wrapper += vecType(ue.compType, comps) + " _f" + std::to_string(ord) + " : ";
			if (ue.sysVal == D3D_NAME_POSITION)
				wrapper += "SV_Position";
			else if (ue.sysVal == D3D_NAME_RENDER_TARGET_ARRAY_INDEX ||
			         ue.sysVal == D3D_NAME_VIEWPORT_ARRAY_INDEX)
				wrapper += ue.semanticName;
			else
				wrapper += ue.semanticName + std::to_string(ue.semanticIndex);
			wrapper += ";\n";
		}
		wrapper += "};\n" + retType + " main(_PB_UPSTREAM_OUT _pb_in)" + retSemantic + " {\n    ";
		if (hasReturn)
			wrapper += "return ";
		wrapper += "_pb_orig_ps_main(";
		static const char *const kSwizzles[] = { ".x", ".x", ".xy", ".xyz", ".xyzw" };
		for (size_t i = 0; i < psNeeds.size(); ++i) {
			if (i > 0)
				wrapper += ", ";
			const auto &need = psNeeds[i];
			const auto &ue = upElems[need.upIdx];
			const unsigned upComps = popMask(ue.mask);
			const std::string fieldRef = "_pb_in._f" + std::to_string(upToField[need.upIdx]);
			std::string expr = fieldRef;
			if (ue.compType != need.compType)
				expr = vecType(need.compType, upComps) + "(" + expr + ")";
			if (upComps == need.comps) {
				wrapper += expr;
			} else if (upComps > need.comps) {
				wrapper += expr + kSwizzles[(std::min)(need.comps, 4u)];
			} else {
				wrapper += vecType(need.compType, need.comps) + "(" + expr;
				for (unsigned pad = upComps; pad < need.comps; ++pad)
					wrapper += ", 0";
				wrapper += ")";
			}
		}
		wrapper += ");\n}\n";

		std::string diag;
		DX12CustomShaderBytecode bytecode;
		if (majorModel == 5) {
			bytecode = CompileWithD3DCompiler(wrapper, define, baseProfile, compileFlags, &absolutePath, &diag, includeMode);
		} else {
			bytecode = CompileWithDxc(wrapper, define, baseProfile, &absolutePath, &diag, compileFlags, includeMode);
			if (!bytecode)
				bytecode = CompileWithD3DCompiler(wrapper, define, baseProfile, compileFlags, &absolutePath, diag.empty() ? &diag : nullptr, includeMode);
		}
		if (bytecode) {
			// Verify the compiled adapted PS input signature actually matches the
			// upstream output register numbers and component masks (guards against
			// HLSL struct packing differences or register gaps).
			Microsoft::WRL::ComPtr<ID3D12ShaderReflection> adaptedRefl;
			D3D12_SHADER_DESC adaptedDesc{};
			bool verified = SUCCEEDED(Reflect(bytecode.data, bytecode.size, &adaptedRefl)) &&
				SUCCEEDED(adaptedRefl->GetDesc(&adaptedDesc));
			for (UINT i = 0; verified && i < adaptedDesc.InputParameters; ++i) {
				D3D12_SIGNATURE_PARAMETER_DESC ap{};
				if (FAILED(adaptedRefl->GetInputParameterDesc(i, &ap)) || !ap.SemanticName) {
					verified = false;
					break;
				}
				if (ap.Register == UINT_MAX)
					continue;
				bool matched = false;
				for (const auto &ue : upElems) {
					const bool posMatch = ap.SystemValueType == D3D_NAME_POSITION &&
						ue.sysVal == D3D_NAME_POSITION && ap.SemanticIndex == ue.semanticIndex;
					const bool nameMatch = !_stricmp(ap.SemanticName, ue.semanticName.c_str()) &&
						ap.SemanticIndex == ue.semanticIndex;
					if ((posMatch || nameMatch) && ue.reg == ap.Register && (ap.Mask & ~ue.mask) == 0) {
						matched = true;
						break;
					}
				}
				if (!matched)
					verified = false;
			}
			if (!verified)
				bytecode = DX12CustomShaderBytecode();
		}
		if (!bytecode && errorText && !diag.empty())
			SetError(errorText, WideFromAscii(diag.c_str()));

		{
			std::lock_guard<std::mutex> lock(gCacheMutex);
			StoreCacheLocked(absolutePath, cacheProfile.c_str(), compileFlags, includeMode,
				bytecode ? bytecode.Duplicate() : DX12CustomShaderBytecode());
		}
		return bytecode;
	}

	// Discards cached bytecode; called on config reload so edited shaders
	// recompile with the new generation.
	static void ClearCache()
	{
		std::lock_guard<std::mutex> lock(gCacheMutex);
		gCache.clear();
	}

	// Enables or disables DX11-style sibling .bin disk caching controlled by
	// [Rendering] cache_shaders.
	static void SetDiskCacheEnabled(bool enabled)
	{
		gDiskCacheEnabled.store(enabled, std::memory_order_release);
	}

	static bool IsDiskCacheEnabled()
	{
		return gDiskCacheEnabled.load(std::memory_order_acquire);
	}

	// Sets [Rendering] recursive_include mode (<=0: root dir, >0: including file dir).
	static void SetIncludeMode(int includeMode)
	{
		gIncludeMode.store(includeMode, std::memory_order_release);
	}

	static int GetIncludeMode()
	{
		return gIncludeMode.load(std::memory_order_acquire);
	}

	static std::wstring DiskCachePath(
		const std::wstring &absolutePath, const char *profile,
		std::optional<uint32_t> compileFlags = std::nullopt)
	{
		if (absolutePath.empty() || !profile || !*profile)
			return L"";
		const uint32_t effectiveFlags = compileFlags.value_or(D3DCOMPILE_OPTIMIZATION_LEVEL3);
		const size_t lastSlash = absolutePath.find_last_of(L"\\/");
		const size_t lastDot = absolutePath.find_last_of(L'.');
		const std::wstring stem = (lastDot != std::wstring::npos &&
			(lastSlash == std::wstring::npos || lastDot > lastSlash))
			? absolutePath.substr(0, lastDot)
			: absolutePath;
		wchar_t suffix[64];
		swprintf_s(suffix, L".%S.%x.bin", profile, static_cast<UINT>(effectiveFlags));
		return stem + suffix;
	}

private:
	// Upstream (VS/DS/GS) output signature element used by CompilePsAdaptedToUpstreamStage.
	struct UpstreamSignatureElement
	{
		std::string semanticName;
		UINT semanticIndex = 0;
		UINT reg = 0;
		D3D_NAME sysVal = D3D_NAME_UNDEFINED;
		D3D_REGISTER_COMPONENT_TYPE compType = D3D_REGISTER_COMPONENT_FLOAT32;
		BYTE mask = 0;
	};

	// Maps one custom PS input parameter to the upstream element that feeds it.
	struct PixelInputBinding
	{
		size_t upIdx = 0;
		D3D_REGISTER_COMPONENT_TYPE compType = D3D_REGISTER_COMPONENT_FLOAT32;
		unsigned comps = 4;
	};

	class CacheEntry
	{
	public:
		FILETIME lastWrite = {};
		DX12CustomShaderBytecode *bytecode = nullptr;

		~CacheEntry()
		{
			delete bytecode;
		}

		CacheEntry() = default;
		CacheEntry(const CacheEntry &) = delete;
		CacheEntry &operator=(const CacheEntry &) = delete;
	};

	struct CacheKey
	{
		std::wstring path;
		std::string profile;
		uint32_t compileFlags = 0;
		bool hasCompileFlags = false;
		int includeMode = 0;

		bool operator==(const CacheKey &other) const
		{
			return path == other.path && profile == other.profile &&
				compileFlags == other.compileFlags && hasCompileFlags == other.hasCompileFlags &&
				includeMode == other.includeMode;
		}
	};

	struct CacheKeyHash
	{
		size_t operator()(const CacheKey &key) const
		{
			size_t h = std::hash<std::wstring>()(key.path) ^
				(std::hash<std::string>()(key.profile) << 1);
			h ^= std::hash<uint32_t>()(key.compileFlags) * 0x9e3779b9u;
			h ^= std::hash<int>()(key.includeMode) * 0x85ebca6bu;
			if (key.hasCompileFlags)
				h ^= 0x517cc1b7u;
			return h;
		}
	};

	static inline std::mutex gCacheMutex;
	static inline std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> gCache;
	static inline std::atomic<bool> gDiskCacheEnabled{ false };
	static inline std::atomic<int> gIncludeMode{ 0 };

	static bool GetFileLastWriteTime(const std::wstring &path, FILETIME *out)
	{
		if (!out || path.empty())
			return false;
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
			return false;
		*out = data.ftLastWriteTime;
		return true;
	}

	// Always load an existing matching-timestamp .bin cache (matching DX11's
	// load_cached_shader); [Rendering] cache_shaders controls writing new caches.
	static DX12CustomShaderBytecode TryLoadDiskCache(
		const std::wstring &sourcePath, const std::wstring &cachePath)
	{
		if (cachePath.empty())
			return DX12CustomShaderBytecode();
		FILETIME sourceTime{}, cacheTime{};
		if (!GetFileLastWriteTime(sourcePath, &sourceTime) ||
			!GetFileLastWriteTime(cachePath, &cacheTime) ||
			CompareFileTime(&sourceTime, &cacheTime) != 0)
			return DX12CustomShaderBytecode();
		FILE *file = _wfsopen(cachePath.c_str(), L"rb", _SH_DENYNO);
		if (!file)
			return DX12CustomShaderBytecode();
		fseek(file, 0, SEEK_END);
		const long size = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (size <= 0) {
			fclose(file);
			return DX12CustomShaderBytecode();
		}
		ID3DBlob *blob = nullptr;
		if (FAILED(D3DCreateBlob(static_cast<SIZE_T>(size), &blob)) || !blob) {
			fclose(file);
			return DX12CustomShaderBytecode();
		}
		const size_t read = fread(blob->GetBufferPointer(), 1, static_cast<size_t>(size), file);
		fclose(file);
		if (read != static_cast<size_t>(size) ||
			!migoto::IsValidDxbcContainer(blob->GetBufferPointer(), static_cast<size_t>(size))) {
			blob->Release();
			return DX12CustomShaderBytecode();
		}
		return DX12CustomShaderBytecode::FromD3DCompile(blob);
	}

	static void SaveDiskCache(
		const std::wstring &sourcePath, const std::wstring &cachePath,
		const DX12CustomShaderBytecode &bytecode)
	{
		if (!gDiskCacheEnabled.load(std::memory_order_acquire) || cachePath.empty() || !bytecode)
			return;
		FILETIME sourceTime{};
		if (!GetFileLastWriteTime(sourcePath, &sourceTime))
			return;
		FILE *file = _wfsopen(cachePath.c_str(), L"wb", _SH_DENYNO);
		if (!file)
			return;
		const bool written = fwrite(bytecode.data, 1, bytecode.size, file) == bytecode.size;
		const bool ok = written && fflush(file) == 0 && fclose(file) == 0;
		if (!ok) {
			DeleteFileW(cachePath.c_str());
			return;
		}
		HANDLE handle = CreateFileW(
			cachePath.c_str(), FILE_WRITE_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (handle != INVALID_HANDLE_VALUE) {
			SetFileTime(handle, nullptr, nullptr, &sourceTime);
			CloseHandle(handle);
		}
	}

	static std::string Utf8FromWide(const std::wstring &text)
	{
		if (text.empty())
			return {};
		const int len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
			nullptr, 0, nullptr, nullptr);
		if (len <= 0)
			return {};
		std::string out(static_cast<size_t>(len), '\0');
		WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
			&out[0], len, nullptr, nullptr);
		return out;
	}

	using DxcCreateInstanceFn = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
	static inline std::once_flag sDxcLoadOnce;
	static inline HMODULE sCompilerModule = nullptr;
	static inline HMODULE sDxilModule = nullptr;
	static inline DxcCreateInstanceFn sCreateInstance = nullptr;
	static inline IDxcUtils *sUtils = nullptr;
	static inline IDxcCompiler3 *sCompiler = nullptr;

	static DX12CustomShaderBytecode CompileWithD3DCompiler(
		const std::string &source, const char *define, const char *profile,
		std::optional<uint32_t> compileFlags = std::nullopt,
		const std::wstring *path = nullptr, std::string *diagnostics = nullptr,
		int includeMode = 0)
	{
		D3D_SHADER_MACRO defines[2] = {};
		defines[0].Name = define;
		defines[0].Definition = "1";
		ID3DBlob *blob = nullptr;
		ID3DBlob *errors = nullptr;
		const UINT flags1 = compileFlags.has_value() ?
			static_cast<UINT>(*compileFlags) : D3DCOMPILE_OPTIMIZATION_LEVEL3;
		std::string sourceNameUtf8;
		std::unique_ptr<DX12CustomShaderFileInclude> includeHandler;
		if (path && !path->empty()) {
			sourceNameUtf8 = Utf8FromWide(*path);
			includeHandler = std::make_unique<DX12CustomShaderFileInclude>(
				std::filesystem::path(*path).parent_path(), includeMode);
		}
		const HRESULT hr = D3DCompile(
			source.data(), source.size(),
			sourceNameUtf8.empty() ? nullptr : sourceNameUtf8.c_str(),
			defines, includeHandler.get(), "main", profile,
			flags1, 0, &blob, &errors);
		if (errors) {
			if (diagnostics && errors->GetBufferPointer() && errors->GetBufferSize())
				diagnostics->assign(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize());
			errors->Release();
		}
		if (FAILED(hr) || !blob)
			return DX12CustomShaderBytecode();
		return DX12CustomShaderBytecode::FromD3DCompile(blob);
	}

	// Minimal COM pointer RAII without WRL (the codebase avoids it).
	template <typename T>
	class DxcComPtr
	{
	public:
		T *p = nullptr;

		~DxcComPtr()
		{
			if (p)
				p->Release();
		}
	};

	static DX12CustomShaderBytecode CompileWithDxc(
		const std::string &source, const char *define, const char *profile,
		const std::wstring *path = nullptr, std::string *diagnostics = nullptr,
		std::optional<uint32_t> compileFlags = std::nullopt,
		int includeMode = 0)
	{
		// dxcompiler/dxil are loaded once per process and never unloaded:
		// IDxcBlob results outlive the compile call (they are cached and
		// released long after), so releasing them into an unloaded module
		// would crash. Load dxil from the SAME directory as dxcompiler (a
		// mismatched pair crashes), falling back to the plain DLL search.
		if (!EnsureDxcLoaded())
			return DX12CustomShaderBytecode();
		DxcComPtr<IDxcUtils> utils;
		DxcComPtr<IDxcCompiler3> compiler;
		if (FAILED(sCreateInstance(CLSID_DxcUtils, __uuidof(IDxcUtils),
				reinterpret_cast<void **>(&utils.p))) ||
		    FAILED(sCreateInstance(CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
				reinterpret_cast<void **>(&compiler.p))))
			return DX12CustomShaderBytecode();
		return RunDxcCompiler(utils.p, compiler.p, source, define, profile, path, diagnostics, compileFlags, includeMode);
	}

	static bool EnsureDxcLoaded()
	{
		std::call_once(sDxcLoadOnce, []() {
			// Prefer the dxcompiler deployed next to THIS module (the build
			// script drops the official pair beside d3d12.dll): a plain
			// LoadLibrary would never probe our directory, and could instead
			// bind a foreign dxcompiler found ahead of it on the search path.
			sCompilerModule = LoadLibraryW(JoinPath(SelfModuleDirectory(), L"dxcompiler.dll").c_str());
			if (!sCompilerModule)
				sCompilerModule = LoadLibraryW(L"dxcompiler.dll");
			if (!sCompilerModule)
				return;
			sDxilModule = LoadLibraryW(L"dxil.dll");
			wchar_t modulePath[MAX_PATH];
			if (GetModuleFileNameW(sCompilerModule, modulePath, MAX_PATH) &&
			    modulePath[0]) {
				PathRemoveFileSpecW(modulePath);
				const std::wstring coLocated = JoinPath(modulePath, L"dxil.dll");
				if (PathFileExistsW(coLocated.c_str())) {
					if (sDxilModule)
						FreeLibrary(sDxilModule);
					sDxilModule = LoadLibraryW(coLocated.c_str());
				}
			}
			sCreateInstance = reinterpret_cast<DxcCreateInstanceFn>(
				GetProcAddress(sCompilerModule, "DxcCreateInstance"));
			if (sCreateInstance) {
				IDxcUtils *utils = nullptr;
				IDxcCompiler3 *compiler = nullptr;
				if (SUCCEEDED(sCreateInstance(CLSID_DxcUtils, __uuidof(IDxcUtils),
						reinterpret_cast<void **>(&utils)))) {
					sUtils = utils; // leaked on purpose: process-lifetime singletons
				}
				if (SUCCEEDED(sCreateInstance(CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
						reinterpret_cast<void **>(&compiler)))) {
					sCompiler = compiler;
				}
			}
		});
		return sCompilerModule != nullptr && sCreateInstance != nullptr && sUtils != nullptr;
	}

	static DX12CustomShaderBytecode RunDxcCompiler(
		IDxcUtils *utils, IDxcCompiler3 *compiler,
		const std::string &source, const char *define, const char *profile,
		const std::wstring *path, std::string *diagnostics,
		std::optional<uint32_t> compileFlags = std::nullopt,
		int includeMode = 0)
	{
		DxcBuffer sourceBuffer = {};
		sourceBuffer.Ptr = source.data();
		sourceBuffer.Size = source.size();
		sourceBuffer.Encoding = DXC_CP_UTF8;

		const auto profileArg = WideFromAscii(profile);
		const auto defineArg = define ? L"-D" + WideFromAscii(define) + L"=1" : L"";
		const auto directory = path ? std::filesystem::path(*path).parent_path().wstring() : L"";
		std::vector<const wchar_t *> args;
		if (path)
			args.push_back(path->c_str());
		args.insert(args.end(), {L"-E", L"main", L"-T", profileArg.c_str()});
		if (!compileFlags.has_value())
			args.push_back(L"-O3");
		Microsoft::WRL::ComPtr<IDxcIncludeHandler> includes;
		if (path) {
			args.insert(args.end(), {L"-I", directory.c_str()});
			includes.Attach(new (std::nothrow) DX12CustomShaderDxcIncludeHandler(
				utils, std::filesystem::path(*path).parent_path(), includeMode));
			if (!includes)
				return {};
		}
		if (compileFlags.has_value()) {
			const uint32_t f = *compileFlags;
			if (f & D3DCOMPILE_DEBUG) args.push_back(L"-Zi");
			if (f & D3DCOMPILE_SKIP_VALIDATION) args.push_back(L"-Vd");
			if (f & D3DCOMPILE_SKIP_OPTIMIZATION) args.push_back(L"-Od");
			if (f & D3DCOMPILE_PACK_MATRIX_ROW_MAJOR) args.push_back(L"-Zpr");
			if (f & D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR) args.push_back(L"-Zpc");
			if (f & D3DCOMPILE_AVOID_FLOW_CONTROL) args.push_back(L"-Gfa");
			if (f & D3DCOMPILE_PREFER_FLOW_CONTROL) args.push_back(L"-Gfp");
			if (f & D3DCOMPILE_ENABLE_STRICTNESS) args.push_back(L"-Ges");
			if (f & D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY) args.push_back(L"-Gec");
			if (f & D3DCOMPILE_IEEE_STRICTNESS) args.push_back(L"-Gis");
			if (!(f & D3DCOMPILE_SKIP_OPTIMIZATION)) {
				const uint32_t optBits = f & (D3DCOMPILE_OPTIMIZATION_LEVEL0 | D3DCOMPILE_OPTIMIZATION_LEVEL3);
				if (optBits == D3DCOMPILE_OPTIMIZATION_LEVEL0)
					args.push_back(L"-O0");
				else if (optBits == D3DCOMPILE_OPTIMIZATION_LEVEL2)
					args.push_back(L"-O2");
				else if (optBits == D3DCOMPILE_OPTIMIZATION_LEVEL3)
					args.push_back(L"-O3");
				else
					args.push_back(L"-O1");
			}
			if (f & D3DCOMPILE_WARNINGS_ARE_ERRORS) args.push_back(L"-WX");
			if (f & D3DCOMPILE_RESOURCES_MAY_ALIAS) args.push_back(L"-res-may-alias");
			if (f & D3DCOMPILE_ALL_RESOURCES_BOUND) args.push_back(L"-all-resources-bound");
		}
		if (define)
			args.push_back(defineArg.c_str());

		DxcComPtr<IDxcResult> result;
		const HRESULT hr = compiler->Compile(
			&sourceBuffer, args.data(), static_cast<UINT32>(args.size()),
			includes.Get(), __uuidof(IDxcResult),
			reinterpret_cast<void **>(&result.p));
		if (FAILED(hr) || !result.p)
			return DX12CustomShaderBytecode();

		if (diagnostics) {
			Microsoft::WRL::ComPtr<IDxcBlobUtf8> messages;
			if (SUCCEEDED(result.p->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr)) && messages && messages->GetStringLength())
				diagnostics->assign(messages->GetStringPointer(), messages->GetStringLength());
		}
		HRESULT status = E_FAIL;
		if (FAILED(result.p->GetStatus(&status)) || FAILED(status))
			return DX12CustomShaderBytecode();

		DxcComPtr<IDxcBlob> objectBlob;
		if (FAILED(result.p->GetOutput(
				DXC_OUT_OBJECT, __uuidof(IDxcBlob),
				reinterpret_cast<void **>(&objectBlob.p), nullptr)))
			return DX12CustomShaderBytecode();
		// FromDxc takes ownership, so detach from the RAII wrapper first:
		// otherwise the wrapper's destructor would release the same blob a
		// second time and underflow its refcount.
		IDxcBlob *detached = objectBlob.p;
		objectBlob.p = nullptr;
		return DX12CustomShaderBytecode::FromDxc(detached);
	}

	static bool IsAbsolutePath(const std::wstring &path)
	{
		return path.size() >= 2 &&
			(path[1] == L':' || path[0] == L'\\' || path[0] == L'/');
	}

	static std::wstring JoinPath(const std::wstring &base, const std::wstring &path)
	{
		if (path.empty())
			return base;
		if (IsAbsolutePath(path))
			return path;
		wchar_t buffer[MAX_PATH];
		wcsncpy_s(buffer, base.c_str(), _TRUNCATE);
		PathAppendW(buffer, path.c_str());
		return buffer;
	}

	// Directory of the d3d12.dll image this code is compiled into (empty when
	// it cannot be determined). Used to find the DXC pair deployed alongside
	// the mod DLL regardless of the host process's DLL search path.
	static std::wstring SelfModuleDirectory()
	{
		HMODULE selfModule = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&SelfModuleDirectory), &selfModule) ||
		    !selfModule)
			return L"";
		wchar_t modulePath[MAX_PATH];
		if (!GetModuleFileNameW(selfModule, modulePath, MAX_PATH) || !modulePath[0])
			return L"";
		PathRemoveFileSpecW(modulePath);
		return modulePath;
	}

	static bool ReadUtf8File(const std::wstring &path, std::string *out)
	{
		if (!out)
			return false;
		out->clear();
		FILE *file = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
		if (!file)
			return false;
		fseek(file, 0, SEEK_END);
		const long size = ftell(file);
		fseek(file, 0, SEEK_SET);
		if (size > 0) {
			out->resize(static_cast<size_t>(size));
			const size_t read = fread(&(*out)[0], 1, out->size(), file);
			fclose(file);
			if (read != out->size())
				return false;
		} else {
			fclose(file);
		}
		if (out->size() >= 3 &&
		    static_cast<unsigned char>((*out)[0]) == 0xef &&
		    static_cast<unsigned char>((*out)[1]) == 0xbb &&
		    static_cast<unsigned char>((*out)[2]) == 0xbf) {
			out->erase(0, 3);
		}
		return true;
	}

	static CacheEntry *LookupCacheLocked(
		const std::wstring &path, const char *profile, std::optional<uint32_t> compileFlags, int includeMode)
	{
		auto found = gCache.find(CacheKey{ path, std::string(profile), compileFlags.value_or(0), compileFlags.has_value(), includeMode });
		if (found == gCache.end())
			return nullptr;
		FILETIME lastWrite = {};
		HANDLE file = CreateFileW(
			path.c_str(), FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file != INVALID_HANDLE_VALUE) {
			GetFileTime(file, nullptr, nullptr, &lastWrite);
			CloseHandle(file);
		}
		if (CompareFileTime(&found->second.lastWrite, &lastWrite) != 0) {
			// Source changed on disk: drop the stale bytecode and recompile.
			gCache.erase(found);
			return nullptr;
		}
		return &found->second;
	}

	static void StoreCacheLocked(
		const std::wstring &path, const char *profile, std::optional<uint32_t> compileFlags, int includeMode,
		DX12CustomShaderBytecode bytecode)
	{
		FILETIME lastWrite = {};
		HANDLE file = CreateFileW(
			path.c_str(), FILE_READ_ATTRIBUTES,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file != INVALID_HANDLE_VALUE) {
			GetFileTime(file, nullptr, nullptr, &lastWrite);
			CloseHandle(file);
		}
		auto inserted = gCache.try_emplace(CacheKey{ path, std::string(profile), compileFlags.value_or(0), compileFlags.has_value(), includeMode });
		CacheEntry &entry = inserted.first->second;
		entry.lastWrite = lastWrite;
		delete entry.bytecode;
		entry.bytecode = new DX12CustomShaderBytecode(std::move(bytecode));
	}

	static std::wstring WideFromAscii(const char *text)
	{
		if (!text || !*text)
			return L"";
		const int length = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
		if (length <= 0)
			return L"";
		std::wstring wide(static_cast<size_t>(length - 1), L'\0');
		MultiByteToWideChar(CP_ACP, 0, text, -1, &wide[0], length);
		return wide;
	}

	static void SetError(std::wstring *errorText, const std::wstring &message)
	{
		if (errorText)
			*errorText = message;
	}
};

} // namespace Bunny

#pragma once

#include <windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>
#include <wrl/wrappers/corewrappers.h>
#include <string>
#include <vector>

namespace migoto {

template<class Log>
class MigotoIncludeHandler : public ID3DInclude
{
	std::vector<std::wstring> dir_stack;
	bool recursive;
	bool legacy;

	void push_dir(const std::wstring& path);
public:
	MigotoIncludeHandler(const wchar_t *path, int includeMode);

	STDMETHOD(Open)(D3D_INCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID *ppData, UINT *pBytes);
	STDMETHOD(Close)(LPCVOID pData);
};

template<class Log>
MigotoIncludeHandler<Log>::MigotoIncludeHandler(const wchar_t *path, int includeMode)
    : recursive(includeMode > 0),
      legacy(includeMode == -1)
{
	push_dir(path);
}

// FXC calls Open/Close in nesting order. The root stays at the front and the
// directory of the current includer stays at the back.
template<class Log>
void MigotoIncludeHandler<Log>::push_dir(const std::wstring& path)
{
    const auto separator = path.find_last_of(L"\\/");
    dir_stack.push_back(separator == std::wstring::npos ? L"" : path.substr(0, separator + 1));
}

inline std::wstring DecodeShaderString(const char* name, UINT encoding)
{
    const int length = MultiByteToWideChar(encoding, MB_ERR_INVALID_CHARS, name, -1, nullptr, 0);
    if (length <= 1) return {};
    std::wstring result(length, L'\0');
    if (!MultiByteToWideChar(encoding, MB_ERR_INVALID_CHARS, name, -1, result.data(), length))
        return {};
    result.pop_back();
    return result;
}

template<class Log>
STDMETHODIMP MigotoIncludeHandler<Log>::Open(D3D_INCLUDE_TYPE type, LPCSTR name, LPCVOID parent, LPCVOID *data, UINT *length) try
{
	Log::Debug("      MigotoIncludeHandler::Open(%p, %u, %s, %p)\n", this, type, name, parent);
	auto filename = DecodeShaderString(name, CP_UTF8);
	if (filename.empty() && legacy)
		filename = DecodeShaderString(name, CP_ACP);
	if (filename.empty())
		return E_INVALIDARG;

	auto path = (recursive ? dir_stack.back() : dir_stack.front()) + filename;
	Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid() && !recursive) {
		// Match D3D_COMPILE_STANDARD_FILE_INCLUDE's working-directory fallback.
		path = filename;
		file.Attach(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	}
	if (!file.IsValid()) {
		Log::Info("      Error opening included file: %s\n", name);
		return E_FAIL;
	}
	Log::Info(type == D3D_INCLUDE_LOCAL ? "      #include \"%s\"\n" : "      #include <%s>\n", name);
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file.Get(), &size) || size.QuadPart < 0 || size.QuadPart > UINT_MAX)
		return E_FAIL;
	const auto count = static_cast<UINT>(size.QuadPart);
	std::unique_ptr<char[]> buffer(new char[count]);
	DWORD read = 0;
	if (!ReadFile(file.Get(), buffer.get(), count, &read, nullptr) || read != count) {
		Log::Info("      Error reading included file.\n");
		return E_FAIL;
	}
	push_dir(path);
	*length = count;
	*data = buffer.release();
	Log::Debug("       -> %p\n", *data);
	return S_OK;
} catch (const std::bad_alloc &) {
	return E_OUTOFMEMORY;
}

template<class Log>
STDMETHODIMP MigotoIncludeHandler<Log>::Close(LPCVOID pData)
{
	Log::Debug("      MigotoIncludeHandler::Close(%p, %p)\n", this, pData);
	delete[] static_cast<const char *>(pData);
	dir_stack.pop_back();
	return S_OK;
}

inline std::string ShaderPathUtf8(const wchar_t* path)
{
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, nullptr, 0, nullptr, nullptr);
    if (!length) return {};
    std::string text(length, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, text.data(), length, nullptr, nullptr))
        return {};
    text.pop_back();
    return text;
}

inline HRESULT NormalizeShaderDiagnostics(ID3DBlob** errors, const char* compilerPath, const std::string& path)
{
    const auto* bytes = static_cast<const char*>((*errors)->GetBufferPointer());
    const size_t size = (*errors)->GetBufferSize();
    const size_t length = size && bytes[size - 1] == '\0' ? size - 1 : size;
    if (!length) return S_OK;
    if (length > INT_MAX) return E_INVALIDARG;

    // FXC accepts UTF-8 input but returns diagnostics in the system ANSI code page.
    const int units = MultiByteToWideChar(CP_ACP, 0, bytes, static_cast<int>(length), nullptr, 0);
    if (!units) return HRESULT_FROM_WIN32(GetLastError());
    std::wstring wide(units, L'\0');
    if (!MultiByteToWideChar(CP_ACP, 0, bytes, static_cast<int>(length), wide.data(), units))
        return HRESULT_FROM_WIN32(GetLastError());
    auto message = ShaderPathUtf8(wide.c_str());
    if (message.empty()) return E_FAIL;

    if (compilerPath) {
        // Restore only source-location prefixes, leaving diagnostic message text intact.
        const size_t nameLength = strlen(compilerPath);
        for (size_t line = 0; line < message.size();) {
            if (message.compare(line, nameLength, compilerPath) == 0 && line + nameLength < message.size() &&
                message[line + nameLength] == '(') {
                message.replace(line, nameLength, path);
                line += path.size();
            }
            line = message.find('\n', line);
            if (line == std::string::npos) break;
            ++line;
        }
    }

    Microsoft::WRL::ComPtr<ID3DBlob> utf8;
    const HRESULT hr = D3DCreateBlob(message.size() + 1, utf8.GetAddressOf());
    if (FAILED(hr)) return hr;
    memcpy(utf8->GetBufferPointer(), message.c_str(), message.size() + 1);
    (*errors)->Release();
    *errors = utf8.Detach();
    return S_OK;
}

template<class Log>
HRESULT CompileShaderWithUnicodePath(const void* source, SIZE_T size, const wchar_t* path,
    const D3D_SHADER_MACRO* defines, const char* entry, const char* target,
    UINT flags, UINT effectFlags, ID3DBlob** code, ID3DBlob** errors, int includeMode)
{
    if (!path) return E_INVALIDARG;
    const auto utf8 = ShaderPathUtf8(path);
    if (utf8.empty()) return E_INVALIDARG;

    MigotoIncludeHandler<Log> includes(path, includeMode);
    const bool ascii = std::all_of(utf8.begin(), utf8.end(), [](unsigned char c) { return c < 128; });
    // An ASCII source name prevents FXC from dropping characters outside the ANSI code page.
    // The include handler uses the real path independently of this diagnostic name.
    constexpr char diagnosticName[] = "C:\\__ProjectBunnyShader__.hlsl";
    const HRESULT hr = D3DCompile(source, size, ascii ? utf8.c_str() : diagnosticName, defines, &includes,
        entry, target, flags, effectFlags, code, errors);
    if (errors && *errors && FAILED(NormalizeShaderDiagnostics(errors, ascii ? nullptr : diagnosticName, utf8)))
        Log::Warning("%s", "    Unable to normalize shader diagnostics to UTF-8\n");
    return hr;
}

} // namespace migoto

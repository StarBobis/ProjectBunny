#pragma once

#include <windows.h>
#include <filesystem>
#include <string>

namespace migoto {

// DX11 resolves explicitly configured relative directories beside the proxy DLL.
inline std::filesystem::path ResolveShaderDirectory(HMODULE module, const std::wstring &value)
{
	const auto end = value.find_last_not_of(L' ');
	if (end == std::wstring::npos || value.find(L'\0') != std::wstring::npos)
		return {};
	std::filesystem::path directory(value.substr(0, end + 1));
	if (!directory.has_root_name() && !directory.has_root_directory()) {
		std::wstring filename(MAX_PATH, L'\0');
		for (;;) {
			const auto count = GetModuleFileNameW(module, filename.data(), static_cast<DWORD>(filename.size()));
			if (!count)
				return {};
			if (count < filename.size()) {
				filename.resize(count);
				break;
			}
			filename.resize(filename.size() * 2);
		}
		directory = std::filesystem::path(filename).parent_path() / directory;
	}
	std::error_code error;
	auto absolute = std::filesystem::absolute(directory, error).lexically_normal();
	if (error)
		return {};
	if (absolute.has_relative_path() && !absolute.has_filename())
		absolute = absolute.parent_path();
	return absolute;
}

}

#pragma once

#include <windows.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>

namespace migoto {

// Each backend supplies its own exclusive file opener and access attributes.
// The destination is replaced only after its caller has closed a complete file.
class StagedFile
{
public:
	StagedFile() = default;
	StagedFile(const StagedFile &) = delete;
	StagedFile &operator=(const StagedFile &) = delete;

	template<class OpenExclusive>
	int Open(FILE **file, const std::wstring &destination, OpenExclusive openExclusive, const wchar_t *mode = L"w")
	{
		int error = EEXIST;
		for (unsigned attempt = 0; attempt < 32 && error == EEXIST; ++attempt) {
			auto candidate = destination + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
				std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
			error = openExclusive(file, candidate.c_str(), mode);
			if (error == 0) {
				path.swap(candidate);
				return 0;
			}
		}
		return error;
	}

	DWORD Replace(const std::wstring &destination) { return Publish(destination, MOVEFILE_REPLACE_EXISTING); }
	DWORD PublishNew(const std::wstring &destination) { return Publish(destination, 0); }

	~StagedFile()
	{
		if (!path.empty())
			DeleteFileW(path.c_str());
	}

private:
	DWORD Publish(const std::wstring &destination, DWORD flags)
	{
		if (!MoveFileExW(path.c_str(), destination.c_str(), flags | MOVEFILE_WRITE_THROUGH))
			return GetLastError();
		path.clear();
		return ERROR_SUCCESS;
	}

	inline static std::atomic<unsigned long long> sequence{0};
	std::wstring path;
};

} // namespace migoto

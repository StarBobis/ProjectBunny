#pragma once

// DX11-compatible hooks_log.txt writer (matching src/DirectX11/User32Hooks.cpp).
// Opened when [Logging] debug = 1 (or log_level = debug). Rotates through
// hooks_log.txt, hooks_log1.txt .. hooks_log10.txt on ERROR_SHARING_VIOLATION.
// Zero hot-path cost when closed (single relaxed atomic check).

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <string>

class DX12HooksLog
{
public:
	static constexpr unsigned kMaxRotationIndex = 10;

	static std::wstring ResolveModuleDirectory(HMODULE module)
	{
		if (!module)
			return {};
		wchar_t modulePath[MAX_PATH] = {};
		const DWORD length = GetModuleFileNameW(module, modulePath, MAX_PATH);
		if (!length || length >= MAX_PATH)
			return {};
		return std::filesystem::path(modulePath).parent_path().wstring();
	}

	static void SetDirectoryOverride(const std::wstring &directory)
	{
		AcquireSRWLockExclusive(&sLock);
		sDirectoryOverride = directory;
		ReleaseSRWLockExclusive(&sLock);
	}

	static bool OpenForModule(HMODULE module)
	{
		std::wstring overrideDir;
		AcquireSRWLockShared(&sLock);
		overrideDir = sDirectoryOverride;
		ReleaseSRWLockShared(&sLock);
		if (!overrideDir.empty())
			return OpenInDirectory(overrideDir);
		const std::wstring modDir = ResolveModuleDirectory(module);
		if (modDir.empty())
			return false;
		return OpenInDirectory(modDir);
	}

	static bool OpenInDirectory(const std::wstring &directory)
	{
		if (directory.empty())
			return false;
		AcquireSRWLockExclusive(&sLock);
		if (sHandle != INVALID_HANDLE_VALUE &&
			_wcsicmp(sDirectory.c_str(), directory.c_str()) == 0) {
			ReleaseSRWLockExclusive(&sLock);
			return true;
		}
		CloseLocked();

		const std::filesystem::path baseDir(directory);
		for (unsigned i = 0; i <= kMaxRotationIndex; ++i) {
			const std::wstring fileName = i == 0
				? L"hooks_log.txt"
				: (L"hooks_log" + std::to_wstring(i) + L".txt");
			const std::wstring candidate = (baseDir / fileName).wstring();
			HANDLE h = CreateFileW(
				candidate.c_str(),
				GENERIC_WRITE,
				FILE_SHARE_READ,
				nullptr,
				CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (h != INVALID_HANDLE_VALUE) {
				sHandle = h;
				sDirectory = directory;
				sActivePath = candidate;
				sOpen.store(true, std::memory_order_release);
				WriteLineLocked("INFO", "3DMigoto DX12 hooks log opened (pid=%lu)",
					static_cast<unsigned long>(GetCurrentProcessId()));
				ReleaseSRWLockExclusive(&sLock);
				return true;
			}
			if (GetLastError() != ERROR_SHARING_VIOLATION)
				break;
		}
		ReleaseSRWLockExclusive(&sLock);
		return false;
	}

	static void Close()
	{
		if (!sOpen.load(std::memory_order_acquire))
			return;
		AcquireSRWLockExclusive(&sLock);
		CloseLocked();
		ReleaseSRWLockExclusive(&sLock);
	}

	static bool IsOpen() noexcept
	{
		return sOpen.load(std::memory_order_acquire);
	}

	static std::wstring ActivePath()
	{
		AcquireSRWLockShared(&sLock);
		std::wstring copy = sActivePath;
		ReleaseSRWLockShared(&sLock);
		return copy;
	}

	static void Write(const char *level, const char *fmt, ...)
	{
		if (!sOpen.load(std::memory_order_relaxed) || !fmt)
			return;
		char body[1024] = {};
		va_list args;
		va_start(args, fmt);
		vsnprintf(body, sizeof(body), fmt, args);
		va_end(args);

		AcquireSRWLockExclusive(&sLock);
		if (sHandle != INVALID_HANDLE_VALUE)
			WriteFormattedLocked(level ? level : "INFO", body);
		ReleaseSRWLockExclusive(&sLock);
	}

private:
	static void CloseLocked()
	{
		if (sHandle != INVALID_HANDLE_VALUE) {
			CloseHandle(sHandle);
			sHandle = INVALID_HANDLE_VALUE;
		}
		sDirectory.clear();
		sActivePath.clear();
		sOpen.store(false, std::memory_order_release);
	}

	static void WriteLineLocked(const char *level, const char *fmt, ...)
	{
		char body[512] = {};
		va_list args;
		va_start(args, fmt);
		vsnprintf(body, sizeof(body), fmt, args);
		va_end(args);
		WriteFormattedLocked(level, body);
	}

	static void WriteFormattedLocked(const char *level, const char *body)
	{
		SYSTEMTIME st{};
		GetLocalTime(&st);
		char line[1200] = {};
		const int len = snprintf(
			line, sizeof(line),
			"%02u:%02u:%02u:%03u [%05lu] | %s | %s\r\n",
			st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
			static_cast<unsigned long>(GetCurrentThreadId()),
			level ? level : "INFO",
			body ? body : "");
		if (len > 0 && sHandle != INVALID_HANDLE_VALUE) {
			const DWORD bytes = static_cast<DWORD>(
				len < static_cast<int>(sizeof(line)) ? len : static_cast<int>(sizeof(line) - 1));
			DWORD written = 0;
			WriteFile(sHandle, line, bytes, &written, nullptr);
		}
	}

	inline static SRWLOCK sLock = SRWLOCK_INIT;
	inline static HANDLE sHandle = INVALID_HANDLE_VALUE;
	inline static std::atomic<bool> sOpen{ false };
	inline static std::wstring sDirectory;
	inline static std::wstring sActivePath;
	inline static std::wstring sDirectoryOverride;
};

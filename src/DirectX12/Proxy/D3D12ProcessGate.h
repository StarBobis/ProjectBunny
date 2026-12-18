#pragma once

// Process gate: decides whether this process should load the proxy.
// Split out of DX12Hooks.h; include that umbrella header from existing code.

#include "../DX12Core.h"

#include "Nektra/NktHookLib.h"
#include "util_min.h"
#include "crc32c.h"
#include "bounded_path_format.h"

#include <d3dcompiler.h>

#include <climits>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <thread>

enum D3D12ProcessGateRole
{
	D3D12ProcessGateRoleReject = 0,
	D3D12ProcessGateRoleBootstrapOnly = 1,
	D3D12ProcessGateRoleTargetRuntime = 2
};

class D3D12ProcessGateDecision
{
public:
	bool allowed = false;
	D3D12ProcessGateRole role = D3D12ProcessGateRoleReject;
	wchar_t reason[256] = {};
	wchar_t modulePath[MAX_PATH] = {};
	wchar_t moduleDirectory[MAX_PATH] = {};
	wchar_t processPath[MAX_PATH] = {};
	wchar_t processDirectory[MAX_PATH] = {};
	wchar_t configPath[MAX_PATH] = {};
	wchar_t target[MAX_PATH] = {};
	wchar_t targets[1024] = {};
	wchar_t loader[MAX_PATH] = {};
	bool checkTargetEvenWithoutLoader = false;
};

class D3D12ProcessGateUtils
{
public:
	static D3D12ProcessGateDecision Evaluate(HINSTANCE module)
	{
		D3D12ProcessGateDecision decision;
		if (!ReadPaths(module, &decision)) {
			if (decision.reason[0] == L'\0')
				CopyReason(&decision, L"path discovery failed");
			return decision;
		}
		return EvaluateDecision(&decision);
	}

	static D3D12ProcessGateDecision EvaluateForPaths(
		const wchar_t *modulePath, const wchar_t *processPath, const wchar_t *configPathOverride = nullptr)
	{
		D3D12ProcessGateDecision decision;
		if (!modulePath || !processPath) {
			CopyReason(&decision, L"invalid paths");
			return decision;
		}
		if (!CopyPathBounded(decision.modulePath, MAX_PATH, modulePath) ||
			!CopyPathBounded(decision.processPath, MAX_PATH, processPath)) {
			CopyReason(&decision, L"path too long");
			return decision;
		}
		NormalizeExtendedPrefix(decision.modulePath, MAX_PATH);
		NormalizeExtendedPrefix(decision.processPath, MAX_PATH);
		if (!CopyPathBounded(decision.moduleDirectory, MAX_PATH, decision.modulePath) ||
			!CopyPathBounded(decision.processDirectory, MAX_PATH, decision.processPath)) {
			CopyReason(&decision, L"directory copy failed");
			return decision;
		}
		wchar_t *modSlash = wcsrchr(decision.moduleDirectory, L'\\');
		wchar_t *procSlash = wcsrchr(decision.processDirectory, L'\\');
		if (!modSlash || !procSlash) {
			CopyReason(&decision, L"path missing separator");
			return decision;
		}
		*modSlash = L'\0';
		*procSlash = L'\0';
		if (configPathOverride && configPathOverride[0]) {
			if (!CopyPathBounded(decision.configPath, MAX_PATH, configPathOverride)) {
				CopyReason(&decision, L"config path too long");
				return decision;
			}
		} else {
			if (!CopyPathBounded(decision.configPath, MAX_PATH, decision.moduleDirectory) ||
				!PathAppendBounded(decision.configPath, MAX_PATH, L"d3dx.ini")) {
				CopyReason(&decision, L"config path discovery failed");
				return decision;
			}
		}
		return EvaluateDecision(&decision);
	}

	static D3D12ProcessGateDecision EvaluateDecision(D3D12ProcessGateDecision *decision)
	{
		if (!decision)
			return {};

		if (ReadLoaderConfig(decision)) {
			const bool hasAnyTarget = decision->target[0] != L'\0' || decision->targets[0] != L'\0';
			const bool hasLoader = decision->loader[0] != L'\0';
			const bool requireTargetCheck = hasLoader || decision->checkTargetEvenWithoutLoader;

			if (hasAnyTarget && MatchesAnyConfiguredTarget(decision->processPath, decision->target, decision->targets)) {
				decision->allowed = true;
				decision->role = D3D12ProcessGateRoleTargetRuntime;
				CopyReason(decision, L"matched configured loader target");
			} else if (MatchesConfiguredLoader(decision->processPath, decision->loader) ||
					IsBootstrapProcess(decision->processPath, decision->moduleDirectory, decision->processDirectory)) {
				decision->allowed = true;
				decision->role = D3D12ProcessGateRoleBootstrapOnly;
				CopyReason(decision, L"matched configured loader bootstrap");
			} else if (!requireTargetCheck && IsDirectoryOrSubdirectory(decision->moduleDirectory, decision->processDirectory)) {
				decision->allowed = true;
				decision->role = D3D12ProcessGateRoleTargetRuntime;
				CopyReason(decision, L"loader absent and within module tree");
			} else {
				CopyReason(decision, L"rejected by configured loader target");
			}
			return *decision;
		}

		if (IsDirectoryOrSubdirectory(decision->moduleDirectory, decision->processDirectory)) {
			decision->allowed = true;
			decision->role = D3D12ProcessGateRoleTargetRuntime;
			CopyReason(decision, L"same directory or subdirectory proxy fallback");
		} else {
			CopyReason(decision, L"no configured target and not within module directory tree");
		}
		return *decision;
	}

	static void NormalizeExtendedPrefix(wchar_t *path, size_t capacity)
	{
		if (!path || capacity == 0)
			return;
		if (wcsncmp(path, L"\\\\?\\UNC\\", 8) == 0) {
			const size_t restLen = wcslen(path + 8);
			if (restLen + 3 <= capacity) {
				memmove(path + 2, path + 8, (restLen + 1) * sizeof(wchar_t));
				path[0] = L'\\';
				path[1] = L'\\';
			}
		} else if (wcsncmp(path, L"\\\\?\\", 4) == 0) {
			const size_t restLen = wcslen(path + 4);
			memmove(path, path + 4, (restLen + 1) * sizeof(wchar_t));
		}
	}

	static bool ReadPaths(HINSTANCE module, D3D12ProcessGateDecision *decision)
	{
		wchar_t *moduleBase = nullptr;
		wchar_t *processBase = nullptr;
		DWORD moduleLength = 0;
		DWORD processLength = 0;

		if (!decision)
			return false;
		// F-200 #8: GetModuleFileNameW returns nSize when the full path does not
		// fit; the buffer then holds a truncated path. Treat that as a failed
		// path discovery so the gate rejects the process instead of comparing
		// directories/configured targets from a different path.
		moduleLength = GetModuleFileNameW(module, decision->modulePath, MAX_PATH);
		if (moduleLength == 0 || moduleLength >= static_cast<DWORD>(MAX_PATH)) {
			CopyReason(decision, L"module path discovery failed (missing or too long)");
			return false;
		}
		processLength = GetModuleFileNameW(nullptr, decision->processPath, MAX_PATH);
		if (processLength == 0 || processLength >= static_cast<DWORD>(MAX_PATH)) {
			CopyReason(decision, L"process path discovery failed (missing or too long)");
			return false;
		}
		NormalizeExtendedPrefix(decision->modulePath, MAX_PATH);
		NormalizeExtendedPrefix(decision->processPath, MAX_PATH);

		if (!CopyPathBounded(decision->moduleDirectory, MAX_PATH, decision->modulePath) ||
			!CopyPathBounded(decision->processDirectory, MAX_PATH, decision->processPath)) {
			CopyReason(decision, L"module directory copy failed (too long)");
			return false;
		}

		moduleBase = wcsrchr(decision->moduleDirectory, L'\\');
		processBase = wcsrchr(decision->processDirectory, L'\\');
		if (!moduleBase || !processBase) {
			CopyReason(decision, L"module directory has no separator");
			return false;
		}

		*moduleBase = L'\0';
		*processBase = L'\0';

		if (!CopyPathBounded(decision->configPath, MAX_PATH, decision->moduleDirectory) ||
			!PathAppendBounded(decision->configPath, MAX_PATH, L"d3dx.ini")) {
			CopyReason(decision, L"config path discovery failed (too long)");
			return false;
		}
		return true;
	}

	static bool ReadLoaderConfig(D3D12ProcessGateDecision *decision)
	{
		HANDLE file = INVALID_HANDLE_VALUE;
		DWORD fileSize = 0;
		DWORD readSize = 0;
		char *buffer = nullptr;
		const char *section = nullptr;
		char targetUtf8[MAX_PATH] = {};
		char targetsUtf8[1024] = {};
		char loaderUtf8[MAX_PATH] = {};
		char checkEvenUtf8[64] = {};
		bool foundTarget = false;
		bool foundTargets = false;
		bool foundLoader = false;
		bool foundCheckEven = false;

		if (!decision)
			return false;

		file = CreateFileW(decision->configPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;

		fileSize = GetFileSize(file, nullptr);
		if (fileSize == INVALID_FILE_SIZE || fileSize == 0)
			goto out_close;

		buffer = new (std::nothrow) char[static_cast<size_t>(fileSize) + 1];
		if (!buffer)
			goto out_close;

		if (!ReadFile(file, buffer, fileSize, &readSize, nullptr) || fileSize != readSize)
			goto out_free;
		buffer[fileSize] = '\0';

		section = find_ini_section_lite(buffer, "loader");
		if (!section)
			goto out_free;
		if (find_ini_setting_lite(section, "target", targetUtf8, MAX_PATH) &&
				MultiByteToWideChar(CP_UTF8, 0, targetUtf8, -1, decision->target, MAX_PATH)) {
			TrimQuotes(decision->target);
			foundTarget = decision->target[0] != L'\0';
		}

		if (find_ini_setting_lite(section, "targets", targetsUtf8, sizeof(targetsUtf8)) &&
				MultiByteToWideChar(CP_UTF8, 0, targetsUtf8, -1, decision->targets, ARRAYSIZE(decision->targets))) {
			TrimQuotes(decision->targets);
			foundTargets = decision->targets[0] != L'\0';
		}

		if (find_ini_setting_lite(section, "loader", loaderUtf8, MAX_PATH) &&
				MultiByteToWideChar(CP_UTF8, 0, loaderUtf8, -1, decision->loader, MAX_PATH)) {
			TrimQuotes(decision->loader);
			foundLoader = decision->loader[0] != L'\0';
		}

		if (find_ini_setting_lite(section, "check_target_even_without_loader", checkEvenUtf8, sizeof(checkEvenUtf8))) {
			decision->checkTargetEvenWithoutLoader =
				_stricmp(checkEvenUtf8, "1") == 0 ||
				_stricmp(checkEvenUtf8, "true") == 0 ||
				_stricmp(checkEvenUtf8, "yes") == 0 ||
				_stricmp(checkEvenUtf8, "on") == 0;
			foundCheckEven = decision->checkTargetEvenWithoutLoader;
		}

	out_free:
		delete [] buffer;
	out_close:
		CloseHandle(file);
		return foundTarget || foundTargets || foundLoader || foundCheckEven;
	}

	static bool MatchesAnyConfiguredTarget(
		const wchar_t *processPath, const wchar_t *singleTarget, const wchar_t *pipeTargets)
	{
		if (MatchesConfiguredTarget(processPath, singleTarget))
			return true;
		if (!pipeTargets || pipeTargets[0] == L'\0')
			return false;
		const wchar_t *cursor = pipeTargets;
		while (*cursor) {
			while (*cursor == L' ' || *cursor == L'\t' || *cursor == L'|')
				++cursor;
			if (!*cursor)
				break;
			const wchar_t *end = cursor;
			while (*end && *end != L'|')
				++end;
			const wchar_t *trimmedEnd = end;
			while (trimmedEnd > cursor && (trimmedEnd[-1] == L' ' || trimmedEnd[-1] == L'\t'))
				--trimmedEnd;
			const size_t len = static_cast<size_t>(trimmedEnd - cursor);
			if (len > 0 && len < MAX_PATH) {
				wchar_t token[MAX_PATH] = {};
				wmemcpy(token, cursor, len);
				token[len] = L'\0';
				TrimQuotes(token);
				if (MatchesConfiguredTarget(processPath, token))
					return true;
			}
			cursor = *end ? end + 1 : end;
		}
		return false;
	}

	static bool MatchesConfiguredTarget(const wchar_t *processPath, const wchar_t *target)
	{
		size_t processLength = 0;
		size_t targetLength = 0;

		if (!processPath || !target || target[0] == L'\0')
			return false;

		processLength = wcslen(processPath);
		targetLength = wcslen(target);
		if (processLength < targetLength)
			return false;

		if (target[0] != L'\\' && target[1] != L':' && processLength > targetLength) {
			if (processPath[processLength - targetLength - 1] != L'\\')
				return false;
		}

		return _wcsicmp(processPath + processLength - targetLength, target) == 0;
	}

	static bool IsSameDirectory(const wchar_t *left, const wchar_t *right)
	{
		if (!left || !right)
			return false;
		return _wcsicmp(left, right) == 0;
	}

	static bool IsDirectoryOrSubdirectory(const wchar_t *rootDir, const wchar_t *candidateDir)
	{
		if (!rootDir || !candidateDir || !rootDir[0] || !candidateDir[0])
			return false;
		size_t rootLen = wcslen(rootDir);
		while (rootLen > 0 && (rootDir[rootLen - 1] == L'\\' || rootDir[rootLen - 1] == L'/'))
			--rootLen;
		size_t candLen = wcslen(candidateDir);
		while (candLen > 0 && (candidateDir[candLen - 1] == L'\\' || candidateDir[candLen - 1] == L'/'))
			--candLen;
		if (candLen < rootLen || rootLen == 0)
			return false;
		if (_wcsnicmp(rootDir, candidateDir, rootLen) != 0)
			return false;
		return candLen == rootLen || candidateDir[rootLen] == L'\\' || candidateDir[rootLen] == L'/';
	}

	static bool MatchesConfiguredLoader(const wchar_t *processPath, const wchar_t *loader)
	{
		const wchar_t *baseName = nullptr;

		if (!processPath || !loader || loader[0] == L'\0')
			return false;

		baseName = wcsrchr(processPath, L'\\');
		if (baseName)
			baseName++;
		else
			baseName = processPath;

		return _wcsicmp(baseName, loader) == 0;
	}

	static bool IsBootstrapProcess(
		const wchar_t *processPath, const wchar_t *moduleDir = nullptr, const wchar_t *processDir = nullptr)
	{
		const wchar_t *baseName = nullptr;

		if (!processPath)
			return false;

		baseName = wcsrchr(processPath, L'\\');
		if (baseName)
			baseName++;
		else
			baseName = processPath;

		if (_wcsicmp(baseName, L"rundll32.exe") == 0)
			return true;
		if (moduleDir && processDir && !IsSameDirectory(moduleDir, processDir))
			return false;
		return _wcsicmp(baseName, L"Run.exe") == 0;
	}

	static const wchar_t *RoleName(D3D12ProcessGateRole role)
	{
		switch (role) {
		case D3D12ProcessGateRoleBootstrapOnly:
			return L"bootstrap";
		case D3D12ProcessGateRoleTargetRuntime:
			return L"target";
		default:
			return L"reject";
		}
	}

	static void TrimQuotes(wchar_t *text)
	{
		size_t length = 0;

		if (!text)
			return;

		length = wcslen(text);
		if (length >= 2 && text[0] == L'"' && text[length - 1] == L'"') {
			memmove(text, text + 1, (length - 2) * sizeof(wchar_t));
			text[length - 2] = L'\0';
		}
	}

	static void CopyReason(D3D12ProcessGateDecision *decision, const wchar_t *reason)
	{
		if (!decision || !reason)
			return;
		wcsncpy_s(decision->reason, 256, reason, _TRUNCATE);
	}

	static void DebugDecision(const D3D12ProcessGateDecision &decision)
	{
		wchar_t line[5 * MAX_PATH + 512] = {};
		_snwprintf_s(line, _countof(line), _TRUNCATE,
			L"[Bunny-D3D12Gate] %s role=%s: pid=%lu process=%s module=%s target=%s loader=%s config=%s reason=%s\n",
			decision.allowed ? L"allow" : L"deny",
			RoleName(decision.role),
			GetCurrentProcessId(),
			decision.processPath,
			decision.modulePath,
			decision.target,
			decision.loader,
			decision.configPath,
			decision.reason);
		OutputDebugStringW(line);
	}
};



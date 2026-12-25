// DX12 crash self-diagnosis (Release and TIMING builds): an unhandled-exception
// filter that writes a structured report plus a worker-thread minidump into
// CrashDumps\ (with %TEMP%\3Dmigoto-DX12-CrashDumps fallback).
#include "DX12CrashReport.h"
#include "Core/DX12Version.h"
#include "Runtime/DX12McpMonitor.h"

#include <dbghelp.h>
#include <tlhelp32.h>

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

#pragma comment(lib, "dbghelp.lib")

namespace
{
	// The stack of a driver entry point is shallow, but a crash under a game's
	// own hook chain is not: 48 frames covers every observed case while keeping
	// the report inside one screenful of log.
	constexpr unsigned kMaxStackFrames = 48;
	constexpr unsigned kBreadcrumbLines = 96;
	constexpr unsigned kMaxThreads = 96;

	LPTOP_LEVEL_EXCEPTION_FILTER gPreviousFilter = nullptr;
	std::atomic<bool> gFilterInstalled{ false };
	std::atomic<int> gLegacyCrashLevel{ 0 };
	CRITICAL_SECTION gLegacyCrashLock;
	std::atomic<bool> gLegacyLockReady{ false };
	// Non-blocking reporter election. A second faulting thread must not
	// interleave lines into the report or write a second dump - and it must
	// never wait for the first one, because the first one may itself be stuck.
	volatile LONG gReportStarted = 0;
	int gLogFd = -1;
	char gLine[1024];
	DWORD64 gOwnModuleBase = 0;
	// Registered by the runtime; see DX12CrashReportSetLogQuiesce.
	bool (*gLogQuiesce)() = nullptr;

	// Pre-spawned standby minidump worker: wakes via SetEvent during a crash
	// with zero thread creation / loader-lock acquisition.
	SRWLOCK gStandbyWorkerLock = SRWLOCK_INIT;
	HANDLE gStandbyWorkerThread = nullptr;
	HANDLE gStandbyRequestEvent = nullptr;
	HANDLE gStandbyDoneEvent = nullptr;
	std::atomic<bool> gStandbyWorkerReady{ false };
	std::atomic<bool> gStandbyWorkerStop{ false };
	volatile LONG gStandbyWorkerBusy = 0;
	std::atomic<uint64_t> gStandbyDumpCount{ 0 };
	std::atomic<DWORD> gStandbyWorkerThreadId{ 0 };
	struct CrashDumpWorkerParams;
	CrashDumpWorkerParams *gStandbyDumpParams = nullptr;
	struct CrashReportWorkerRequest
	{
		EXCEPTION_POINTERS *exception = nullptr;
		DWORD faultingThreadId = 0;
	};
	CrashReportWorkerRequest gStandbyReportRequest = {};
	std::atomic<bool> gStandbyReportPending{ false };
	void WriteReport(EXCEPTION_POINTERS *exception, DWORD faultingThreadId);

	struct CrashDumpWorkerParams
	{
		EXCEPTION_POINTERS *exception = nullptr;
		DWORD faultingThreadId = 0;
		const wchar_t *directory = nullptr;
		const wchar_t *stamp = nullptr;
		bool includeCodeCallback = false;
		bool reportEvents = true;
		wchar_t outputPath[MAX_PATH] = {};
		bool succeeded = false;
	};

	bool EnsureWritableDirectory(const wchar_t *dir)
	{
		if (!dir || !dir[0])
			return false;
		if (!CreateDirectoryW(dir, nullptr)) {
			const DWORD err = GetLastError();
			if (err != ERROR_ALREADY_EXISTS)
				return false;
			const DWORD attrs = GetFileAttributesW(dir);
			if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
				return false;
		}
		wchar_t probe[MAX_PATH] = {};
		if (_snwprintf_s(probe, _countof(probe), _TRUNCATE, L"%s\\.dx12_probe_%lu_%lu.tmp",
				dir, GetCurrentProcessId(), GetCurrentThreadId()) < 0)
			return false;
		HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (h == INVALID_HANDLE_VALUE)
			return false;
		CloseHandle(h);
		return true;
	}

	bool ResolveCrashDumpDirectoryInternal(
		const wchar_t *preferredBaseDir, wchar_t *outDir, size_t capacity)
	{
		if (!outDir || capacity == 0)
			return false;
		outDir[0] = L'\0';
		if (preferredBaseDir && preferredBaseDir[0]) {
			wchar_t candidate[MAX_PATH] = {};
			if (_snwprintf_s(candidate, _countof(candidate), _TRUNCATE, L"%s\\CrashDumps",
					preferredBaseDir) >= 0 && EnsureWritableDirectory(candidate)) {
				wcsncpy_s(outDir, capacity, candidate, _TRUNCATE);
				return true;
			}
		}
		wchar_t tempDir[MAX_PATH] = {};
		const DWORD tempLen = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
		if (tempLen > 0 && tempLen < ARRAYSIZE(tempDir)) {
			while (tempLen > 0 && tempDir[wcslen(tempDir) - 1] == L'\\')
				tempDir[wcslen(tempDir) - 1] = L'\0';
			wchar_t fallback[MAX_PATH] = {};
			if (_snwprintf_s(fallback, _countof(fallback), _TRUNCATE,
					L"%s\\3Dmigoto-DX12-CrashDumps", tempDir) >= 0 &&
				EnsureWritableDirectory(fallback)) {
				wcsncpy_s(outDir, capacity, fallback, _TRUNCATE);
				return true;
			}
		}
		return false;
	}

	// The deployed d3d12.dll sits next to the d3d12_log.txt the user reads and
	// the d3d12.pdb the TIMING build copies there, so the report lands where the
	// evidence already is.
	bool ModuleDirectory(wchar_t *directory, size_t capacity)
	{
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&DX12CrashReportInstall), &module) ||
			!module)
			return false;
		gOwnModuleBase = reinterpret_cast<DWORD64>(module);
		if (!GetModuleFileNameW(module, directory, static_cast<DWORD>(capacity)))
			return false;
		wchar_t *slash = wcsrchr(directory, L'\\');
		if (!slash)
			return false;
		*slash = L'\0';
		return true;
	}

	// "nvwgf2umx.dll+0x14bcce" - the same shape the log already uses for stack
	// frames, so nothing has to be decoded before the module is recognized.
	void DescribeAddress(DWORD64 address, char *text, size_t capacity)
	{
		HMODULE module = nullptr;
		if (address && GetModuleHandleExA(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(address)), &module) &&
			module) {
			char path[MAX_PATH] = {};
			GetModuleFileNameA(module, path, ARRAYSIZE(path));
			const char *name = strrchr(path, '\\');
			name = name ? name + 1 : path;
			snprintf(text, capacity, "%s+0x%llx", name,
				static_cast<unsigned long long>(
					address - reinterpret_cast<DWORD64>(module)));
			return;
		}
		snprintf(text, capacity, "0x%llx", static_cast<unsigned long long>(address));
	}

	// Lines use the logger's own "time=...,func=...,key=value" shape so the
	// crash block reads like the rest of d3d12_log.txt and the existing
	// analysis scripts keep working on it.
	void Report(const char *func, const char *format, ...)
	{
		int length = snprintf(gLine, sizeof(gLine), "time=%llu,func=%s,",
			static_cast<unsigned long long>(GetTickCount64()), func);
		if (length < 0 || length >= static_cast<int>(sizeof(gLine)))
			return;
		va_list args;
		va_start(args, format);
		const int written =
			vsnprintf(gLine + length, sizeof(gLine) - length, format, args);
		va_end(args);
		if (written < 0)
			return;
		size_t total = static_cast<size_t>(length) + static_cast<size_t>(written);
		if (total > sizeof(gLine) - 2)
			total = sizeof(gLine) - 2;
		gLine[total] = '\0';
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Warning, gLine);
		gLine[total++] = '\n';
		// One unbuffered write per line: the process can die in the middle of
		// its own report, and a buffered report that never reaches the disk is
		// exactly the failure this file exists to remove.
		if (gLogFd >= 0)
			_write(gLogFd, gLine, static_cast<unsigned>(total));
	}

	// dbghelp needs the unwind tables of every module on the stack, otherwise
	// StackWalk64 stops at the first frame outside our own DLL - which is the
	// half of the stack (game -> dxgi -> D3D12Core -> driver) that matters.
	void LoadUnwindTables(HANDLE process, const wchar_t *directory)
	{
		SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS |
			SYMOPT_FAIL_CRITICAL_ERRORS);
		// FALSE: never invade. Symbolizing the whole process here would probe
		// the symbol path for every loaded module, and the DX12 dbghelp guard
		// deliberately keeps that path offline.
		if (!SymInitializeW(process, directory, FALSE)) {
			// A session may already exist (the game's own crash reporter
			// initializes dbghelp first). Keep going on that one.
			SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
		}

		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
		if (snapshot != INVALID_HANDLE_VALUE) {
			MODULEENTRY32W entry = {};
			entry.dwSize = sizeof(entry);
			if (Module32FirstW(snapshot, &entry)) {
				do {
					SymLoadModuleExW(process, nullptr, entry.szExePath, nullptr,
						reinterpret_cast<DWORD64>(entry.modBaseAddr),
						entry.modBaseSize, nullptr, 0);
				} while (Module32NextW(snapshot, &entry));
			}
			CloseHandle(snapshot);
		}
	}

	// Names only for our own module: its PDB is deployed next to the DLL by the
	// TIMING build, while every other module's PDB is either absent locally or
	// behind the symbol server this runtime keeps offline.
	void SymbolizeOwnFrame(DWORD64 address, char *symbol, size_t symbolCapacity,
		char *line, size_t lineCapacity)
	{
		symbol[0] = '\0';
		line[0] = '\0';
		if (!gOwnModuleBase || address < gOwnModuleBase)
			return;

		char buffer[sizeof(SYMBOL_INFO) + 2048] = {};
		SYMBOL_INFO *info = reinterpret_cast<SYMBOL_INFO*>(buffer);
		info->SizeOfStruct = sizeof(SYMBOL_INFO);
		info->MaxNameLen = 2048;
		DWORD64 displacement = 0;
		if (SymFromAddr(GetCurrentProcess(), address, &displacement, info)) {
			snprintf(symbol, symbolCapacity, "%s+0x%llx", info->Name,
				static_cast<unsigned long long>(displacement));
			IMAGEHLP_LINE64 source = {};
			source.SizeOfStruct = sizeof(source);
			DWORD lineDisplacement = 0;
			if (SymGetLineFromAddr64(GetCurrentProcess(), address, &lineDisplacement, &source)) {
				const char *file = strrchr(source.FileName, '\\');
				snprintf(line, lineCapacity, "%s:%lu",
					file ? file + 1 : source.FileName, source.LineNumber);
			}
		}
	}

	// A normal minidump omits image code and expects the debugger to reload it
	// from disk. That fails for WoLong: the running callsite bytes differ from
	// the on-disk image. Preserve three executable pages around each fault-stack
	// PC, not every module's code or the full address space (at most 576 KiB).
	constexpr ULONG kCodePageBytes = 4096;
	constexpr unsigned kMaxCodePages = kMaxStackFrames * 3;
	struct CodePage
	{
		ULONG64 address = 0;
	};
	CodePage gCodePages[kMaxCodePages] = {};
	unsigned gCodePageCount = 0;
	unsigned gCodePageCursor = 0;
	BYTE gCodePageScratch[kCodePageBytes] = {};

	void CaptureStackCode(DWORD64 pc)
	{
		MEMORY_BASIC_INFORMATION pcInfo = {};
		if (!pc || !VirtualQuery(reinterpret_cast<void*>(pc), &pcInfo, sizeof(pcInfo)))
			return;
		const DWORD64 page = pc & ~static_cast<DWORD64>(kCodePageBytes - 1);
		for (int delta = -1; delta <= 1; ++delta) {
			if (delta < 0 && page < kCodePageBytes)
				continue;
			const DWORD64 address = delta < 0 ? page - kCodePageBytes :
				page + static_cast<DWORD64>(delta) * kCodePageBytes;
			bool duplicate = false;
			for (unsigned index = 0; index < gCodePageCount; ++index)
				duplicate |= gCodePages[index].address == address;
			if (duplicate || gCodePageCount == kMaxCodePages)
				continue;
			MEMORY_BASIC_INFORMATION info = {};
			if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) ||
				info.State != MEM_COMMIT || info.AllocationBase != pcInfo.AllocationBase ||
				(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(info.Protect & 0xf0))
				continue;
			SIZE_T bytes = 0;
			if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address),
					gCodePageScratch, sizeof(gCodePageScratch), &bytes) || bytes != sizeof(gCodePageScratch))
				continue;
			// The hash also lets a dump reader detect changes between stack
			// capture and MiniDumpWriteDump, instead of trusting stale disk code.
			ULONG hash = 2166136261u;
			for (BYTE value : gCodePageScratch)
				hash = (hash ^ value) * 16777619u;
			gCodePages[gCodePageCount++].address = address;
			char where[192] = {};
			DescribeAddress(address, where, sizeof(where));
			Report("DX12CrashCode", "event=requested,address=0x%llx,bytes=%lu,fnv1a=0x%08lx,where=%s",
				static_cast<unsigned long long>(address), kCodePageBytes, hash, where);
		}
	}

	BOOL CALLBACK DumpMemoryCallback(PVOID, const PMINIDUMP_CALLBACK_INPUT input,
		PMINIDUMP_CALLBACK_OUTPUT output)
	{
		if (input->CallbackType == ReadMemoryFailureCallback) {
			// DbgHelp identifies optional memory that disappeared during capture.
			output->Status = S_OK;
			return TRUE;
		}
		if (input->CallbackType != MemoryCallback)
			return TRUE;
		if (gCodePageCursor == gCodePageCount)
			return FALSE;
		output->MemoryBase = gCodePages[gCodePageCursor++].address;
		output->MemorySize = kCodePageBytes;
		return TRUE;
	}

	// The faulting thread's own stack, walked with the unwind tables loaded
	// above. This is the half a minidump cannot give on its own: module order
	// plus the wrapper's function names, in the log, without a debugger.
	void ReportStack(HANDLE process, HANDLE thread, const CONTEXT &context, DWORD threadId)
	{
		STACKFRAME64 frame = {};
		frame.AddrPC.Offset = context.Rip;
		frame.AddrPC.Mode = AddrModeFlat;
		frame.AddrFrame.Offset = context.Rbp;
		frame.AddrFrame.Mode = AddrModeFlat;
		frame.AddrStack.Offset = context.Rsp;
		frame.AddrStack.Mode = AddrModeFlat;

		CaptureStackCode(context.Rip); // Still useful if unwinding itself fails.
		CONTEXT walkContext = context;
		unsigned reported = 0;
		for (unsigned index = 0; index < kMaxStackFrames; ++index) {
			if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame,
					&walkContext, nullptr, SymFunctionTableAccess64, SymGetModuleBase64,
					nullptr))
				break;
			if (!frame.AddrPC.Offset)
				break;
			CaptureStackCode(frame.AddrPC.Offset);

			char where[192] = {};
			char symbol[512] = {};
			char line[160] = {};
			DescribeAddress(frame.AddrPC.Offset, where, sizeof(where));
			SymbolizeOwnFrame(frame.AddrPC.Offset, symbol, sizeof(symbol), line, sizeof(line));
			Report("DX12CrashStack", "threadId=%lu,frame=%u,address=0x%llx,where=%s,symbol=%s,line=%s",
				threadId, reported,
				static_cast<unsigned long long>(frame.AddrPC.Offset),
				where, symbol[0] ? symbol : "<none>", line[0] ? line : "<none>");
			++reported;
		}
		if (!reported)
			Report("DX12CrashStack", "threadId=%lu,frame=0,status=unwalkable", threadId);
	}

	// Every other thread's instruction pointer: enough to see whether the
	// process was mid-frame, parked on a fence, or equally deep in the driver
	// when the faulting thread died.
	void ReportThreadContexts(DWORD faultingThreadId)
	{
		const DWORD processId = GetCurrentProcessId();
		const DWORD selfId = GetCurrentThreadId();
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
			return;

		THREADENTRY32 entry = {};
		entry.dwSize = sizeof(entry);
		unsigned reported = 0;
		if (Thread32First(snapshot, &entry)) {
			do {
				if (entry.th32OwnerProcessID != processId || entry.th32ThreadID == selfId ||
					entry.th32ThreadID == faultingThreadId)
					continue;
				if (reported >= kMaxThreads)
					break;
				HANDLE thread = OpenThread(
					THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
					FALSE, entry.th32ThreadID);
				if (!thread)
					continue;
				if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
					CONTEXT context = {};
					context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
					if (GetThreadContext(thread, &context)) {
						char where[192] = {};
						DescribeAddress(context.Rip, where, sizeof(where));
						Report("DX12CrashThread", "threadId=%lu,rip=0x%llx,where=%s,faulting=%s",
							entry.th32ThreadID,
							static_cast<unsigned long long>(context.Rip), where,
							entry.th32ThreadID == faultingThreadId ? "true" : "false");
						++reported;
					}
					ResumeThread(thread);
				}
				CloseHandle(thread);
			} while (Thread32Next(snapshot, &entry));
		}
		CloseHandle(snapshot);
	}

	// Which wrapper scope led here. The ring is process-wide, so entries from
	// the faulting thread are flagged and printed last-first: they answer "what
	// was our code doing", the rest show what the other threads were doing.
	void ReportBreadcrumbs(DWORD faultingThreadId)
	{
		using namespace DX12CrashBreadcrumbDetail;
		const unsigned written = gWriteIndex.load(std::memory_order_relaxed);
		const unsigned available = written < kCapacity ? written : kCapacity;
		const unsigned count = available < kBreadcrumbLines ? available : kBreadcrumbLines;
		const DWORD now = GetTickCount();
		Report("DX12CrashBreadcrumb",
			"event=summary,written=%u,kept=%u,faultingThreadId=%lu,capacity=%u",
			written, count, faultingThreadId, kCapacity);
		for (unsigned index = count; index-- > 0;) {
			const unsigned sequence = written - 1 - index;
			const Entry &entry = gEntries[sequence % kCapacity];
			if (!entry.scope)
				continue;
			Report("DX12CrashBreadcrumb",
				"seq=%u,ageMs=%lu,threadId=%lu,crashThread=%s,scope=%s",
				sequence, static_cast<unsigned long>(now - entry.tick), entry.threadId,
				entry.threadId == faultingThreadId ? "true" : "false", entry.scope);
		}
	}

	void WriteDumpDirect(CrashDumpWorkerParams *params)
	{
		if (!params || !params->directory || !params->stamp)
			return;
		wchar_t path[MAX_PATH] = {};
		if (_snwprintf_s(path, _countof(path), _TRUNCATE, L"%s\\dx12_crash_%s.dmp",
				params->directory, params->stamp) < 0) {
			if (params->reportEvents)
				Report("DX12CrashDump", "status=path_too_long");
			return;
		}

		wchar_t temporary[MAX_PATH] = {};
		if (_snwprintf_s(temporary, _countof(temporary), _TRUNCATE, L"%s.%lu.tmp",
				path, GetCurrentProcessId()) < 0) {
			if (params->reportEvents)
				Report("DX12CrashDump", "status=path_too_long");
			return;
		}
		HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr,
			CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			if (params->reportEvents)
				Report("DX12CrashDump", "status=create_failed,error=%lu,path=%S",
					GetLastError(), path);
			return;
		}

		MINIDUMP_EXCEPTION_INFORMATION dumpInfo = {};
		MINIDUMP_EXCEPTION_INFORMATION *dumpInfoPtr = nullptr;
		if (params->exception) {
			dumpInfo.ThreadId = params->faultingThreadId;
			dumpInfo.ExceptionPointers = params->exception;
			dumpInfo.ClientPointers = FALSE;
			dumpInfoPtr = &dumpInfo;
		}
		const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
			MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
			MiniDumpWithUnloadedModules | MiniDumpWithFullMemoryInfo);
		gCodePageCursor = 0;
		MINIDUMP_CALLBACK_INFORMATION callback = {};
		callback.CallbackRoutine = DumpMemoryCallback;
		MINIDUMP_CALLBACK_INFORMATION *callbackPtr =
			params->includeCodeCallback ? &callback : nullptr;
		BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
			file, type, dumpInfoPtr, nullptr, callbackPtr);
		DWORD error = ok ? ERROR_SUCCESS : GetLastError();
		if (!ok && (error == ERROR_PARTIAL_COPY || error == static_cast<DWORD>(HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY)))) {
			if (params->reportEvents)
				Report("DX12CrashDump", "status=retry_core_streams,error=%lu", error);
			LARGE_INTEGER start{};
			const auto core = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo |
				MiniDumpWithUnloadedModules | MiniDumpWithFullMemoryInfo);
			ok = SetFilePointerEx(file, start, nullptr, FILE_BEGIN) && SetEndOfFile(file) &&
				MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, core, dumpInfoPtr, nullptr, nullptr);
			error = ok ? ERROR_SUCCESS : GetLastError();
		}
		LARGE_INTEGER size = {};
		GetFileSizeEx(file, &size);
		CloseHandle(file);
		if (ok && MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING)) {
			wcsncpy_s(params->outputPath, ARRAYSIZE(params->outputPath), path, _TRUNCATE);
			params->succeeded = true;
			if (params->reportEvents)
				Report("DX12CrashDump", "status=ok,bytes=%lld,path=%S",
					static_cast<long long>(size.QuadPart), path);
			return;
		}
		if (ok)
			error = GetLastError();
		DeleteFileW(temporary);
		if (params->reportEvents)
			Report("DX12CrashDump", "status=write_failed,error=%lu,path=%S", error, path);
	}

	DWORD WINAPI CrashDumpWorkerThreadProc(LPVOID param)
	{
		WriteDumpDirect(static_cast<CrashDumpWorkerParams *>(param));
		return 0;
	}

	DWORD WINAPI StandbyCrashWorkerThreadProc(LPVOID)
	{
		gStandbyWorkerThreadId.store(GetCurrentThreadId(), std::memory_order_release);
		for (;;) {
			if (WaitForSingleObject(gStandbyRequestEvent, INFINITE) != WAIT_OBJECT_0)
				break;
			if (gStandbyWorkerStop.load(std::memory_order_acquire))
				break;
			if (gStandbyReportPending.exchange(false, std::memory_order_acq_rel)) {
				const CrashReportWorkerRequest req = gStandbyReportRequest;
				gStandbyReportRequest = {};
				WriteReport(req.exception, req.faultingThreadId);
			} else {
				CrashDumpWorkerParams *params = gStandbyDumpParams;
				gStandbyDumpParams = nullptr;
				if (params)
					WriteDumpDirect(params);
			}
			if (gStandbyDoneEvent)
				SetEvent(gStandbyDoneEvent);
		}
		gStandbyWorkerThreadId.store(0, std::memory_order_release);
		gStandbyWorkerReady.store(false, std::memory_order_release);
		return 0;
	}

	void EnsureStandbyWorkerSpawned()
	{
		if (gStandbyWorkerReady.load(std::memory_order_acquire))
			return;
		AcquireSRWLockExclusive(&gStandbyWorkerLock);
		if (!gStandbyWorkerReady.load(std::memory_order_relaxed)) {
			gStandbyWorkerStop.store(false, std::memory_order_release);
			if (!gStandbyRequestEvent)
				gStandbyRequestEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!gStandbyDoneEvent)
				gStandbyDoneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (gStandbyRequestEvent && gStandbyDoneEvent && !gStandbyWorkerThread) {
				gStandbyWorkerThread = CreateThread(
					nullptr, 0, StandbyCrashWorkerThreadProc, nullptr, 0, nullptr);
			}
			if (gStandbyWorkerThread)
				gStandbyWorkerReady.store(true, std::memory_order_release);
		}
		ReleaseSRWLockExclusive(&gStandbyWorkerLock);
	}

	// Runs MiniDumpWriteDump on the pre-spawned standby worker thread so
	// stack-overflow / loader-lock / heap-corruption crashes never need
	// CreateThread during the fault. Falls back to CreateThread / direct write
	// if the standby worker was not pre-spawned.
	bool WriteDumpOnWorkerThread(CrashDumpWorkerParams *params)
	{
		if (!params)
			return false;
		// When WriteReport itself was offloaded onto the standby worker thread
		// (e.g. stack overflow on the faulting thread), we are already on the
		// clean worker stack and must write the dump directly without re-waiting.
		const DWORD standbyTid = gStandbyWorkerThreadId.load(std::memory_order_acquire);
		if (standbyTid != 0 && GetCurrentThreadId() == standbyTid) {
			WriteDumpDirect(params);
			gStandbyDumpCount.fetch_add(1, std::memory_order_relaxed);
			return params->succeeded;
		}
		if (gStandbyWorkerReady.load(std::memory_order_acquire) &&
			gStandbyRequestEvent && gStandbyDoneEvent &&
			InterlockedCompareExchange(&gStandbyWorkerBusy, 1, 0) == 0) {
			ResetEvent(gStandbyDoneEvent);
			gStandbyDumpParams = params;
			SetEvent(gStandbyRequestEvent);
			const DWORD wait = WaitForSingleObject(gStandbyDoneEvent, 15000);
			if (wait == WAIT_OBJECT_0)
				gStandbyDumpCount.fetch_add(1, std::memory_order_relaxed);
			InterlockedExchange(&gStandbyWorkerBusy, 0);
			if (wait == WAIT_OBJECT_0)
				return params->succeeded;
		}
		HANDLE worker = CreateThread(nullptr, 0, CrashDumpWorkerThreadProc, params, 0, nullptr);
		if (worker) {
			WaitForSingleObject(worker, 15000);
			CloseHandle(worker);
			return params->succeeded;
		}
		// Fallback on current thread if thread creation itself fails.
		WriteDumpDirect(params);
		return params->succeeded;
	}

	void WriteDump(EXCEPTION_POINTERS *exception, DWORD faultingThreadId,
		const wchar_t *directory, const wchar_t *stamp)
	{
		CrashDumpWorkerParams params;
		params.exception = exception;
		params.faultingThreadId = faultingThreadId;
		params.directory = directory;
		params.stamp = stamp;
		params.includeCodeCallback = true;
		params.reportEvents = true;
		WriteDumpOnWorkerThread(&params);
	}

	void WriteReport(EXCEPTION_POINTERS *exception, DWORD faultingThreadId)
	{
		DX12McpMonitor::Emit(DX12McpMonitor::Kind::Failure, "unhandled_exception",
			exception && exception->ExceptionRecord ? exception->ExceptionRecord->ExceptionCode : 0);
		wchar_t directory[MAX_PATH] = {};
		if (!ModuleDirectory(directory, ARRAYSIZE(directory)))
			return;
		wchar_t dumpDirectory[MAX_PATH] = {};
		if (!ResolveCrashDumpDirectoryInternal(directory, dumpDirectory, ARRAYSIZE(dumpDirectory)))
			wcsncpy_s(dumpDirectory, ARRAYSIZE(dumpDirectory), directory, _TRUNCATE);

		SYSTEMTIME now = {};
		GetLocalTime(&now);
		wchar_t stamp[64] = {};
		swprintf(stamp, ARRAYSIZE(stamp), L"%04u%02u%02u-%02u%02u%02u-%03u-pid%lu",
			now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
			now.wMilliseconds, static_cast<unsigned long>(GetCurrentProcessId()));

		const bool logIsFree = gLogQuiesce ? gLogQuiesce() : true;
		wchar_t logPath[MAX_PATH] = {};
		swprintf(logPath, ARRAYSIZE(logPath), L"%s\\d3d12_log.txt", directory);
		const bool hasExistingLog = GetFileAttributesW(logPath) != INVALID_FILE_ATTRIBUTES;
		wchar_t reportPath[MAX_PATH] = {};
		const bool appendToLog = logIsFree && hasExistingLog;
		if (appendToLog)
			wcscpy_s(reportPath, logPath);
		else
			swprintf(reportPath, ARRAYSIZE(reportPath),
				L"%s\\dx12_crash_%s.txt", dumpDirectory, stamp);

		gLogFd = -1;
		if (_wsopen_s(&gLogFd, reportPath,
				_O_WRONLY | _O_APPEND | _O_CREAT | _O_BINARY, _SH_DENYNO,
				_S_IREAD | _S_IWRITE) != 0)
			gLogFd = -1;
		const DWORD threadId = faultingThreadId ? faultingThreadId : GetCurrentThreadId();
		const bool offloaded = (threadId != GetCurrentThreadId());
		Report("DX12Crash", "event=detected,version=%s,threadId=%lu,mode=%s,offloaded=%s",
			MigotoDx12FileVersionString(), threadId, appendToLog ? "log" : "separate_file",
			offloaded ? "true" : "false");

		unsigned recordIndex = 0;
		for (EXCEPTION_RECORD *record = exception ? exception->ExceptionRecord : nullptr;
			record; record = record->ExceptionRecord, ++recordIndex) {
			char where[192] = {};
			DescribeAddress(reinterpret_cast<DWORD64>(record->ExceptionAddress),
				where, sizeof(where));
			char access[96] = {};
			if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
				record->NumberParameters >= 2) {
				const ULONG_PTR kind = record->ExceptionInformation[0];
				snprintf(access, sizeof(access), ",access=%s,accessAddress=0x%llx",
					kind == 0 ? "read" : (kind == 1 ? "write" : "execute"),
					static_cast<unsigned long long>(record->ExceptionInformation[1]));
			}
			Report("DX12CrashRecord",
				"record=%u,code=0x%08lx,flags=0x%lx,address=0x%llx,where=%s%s",
				recordIndex, record->ExceptionCode, record->ExceptionFlags,
				static_cast<unsigned long long>(
					reinterpret_cast<ULONG_PTR>(record->ExceptionAddress)),
				where, access);
		}

		CONTEXT context = {};
		if (exception && exception->ContextRecord)
			context = *exception->ContextRecord;
		Report("DX12CrashContext",
			"threadId=%lu,rip=0x%llx,rsp=0x%llx,rbp=0x%llx,"
			"rax=0x%llx,rbx=0x%llx,rcx=0x%llx,rdx=0x%llx,"
			"rsi=0x%llx,rdi=0x%llx,r8=0x%llx,r9=0x%llx,"
			"r10=0x%llx,r11=0x%llx,r12=0x%llx,r13=0x%llx,r14=0x%llx,r15=0x%llx",
			threadId,
			static_cast<unsigned long long>(context.Rip),
			static_cast<unsigned long long>(context.Rsp),
			static_cast<unsigned long long>(context.Rbp),
			static_cast<unsigned long long>(context.Rax),
			static_cast<unsigned long long>(context.Rbx),
			static_cast<unsigned long long>(context.Rcx),
			static_cast<unsigned long long>(context.Rdx),
			static_cast<unsigned long long>(context.Rsi),
			static_cast<unsigned long long>(context.Rdi),
			static_cast<unsigned long long>(context.R8),
			static_cast<unsigned long long>(context.R9),
			static_cast<unsigned long long>(context.R10),
			static_cast<unsigned long long>(context.R11),
			static_cast<unsigned long long>(context.R12),
			static_cast<unsigned long long>(context.R13),
			static_cast<unsigned long long>(context.R14),
			static_cast<unsigned long long>(context.R15));

		const HANDLE process = GetCurrentProcess();
		LoadUnwindTables(process, directory);
		if (exception && exception->ContextRecord) {
			HANDLE walkThread = GetCurrentThread();
			HANDLE openedFaultingThread = nullptr;
			if (offloaded) {
				openedFaultingThread = OpenThread(
					THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, threadId);
				if (openedFaultingThread)
					walkThread = openedFaultingThread;
			}
			ReportStack(process, walkThread, context, threadId);
			if (openedFaultingThread)
				CloseHandle(openedFaultingThread);
		}
		ReportThreadContexts(threadId);
		ReportBreadcrumbs(threadId);

		// Last, because MiniDumpWriteDump suspends every other thread: by now
		// the machine-readable part of the report is already on disk.
		WriteDump(exception, threadId, dumpDirectory, stamp);

		Report("DX12Crash", "event=report_done,file=%S,mode=%s", reportPath,
			appendToLog ? "log" : "separate_file");
		if (gLogFd >= 0)
			_close(gLogFd);
		gLogFd = -1;
	}

	bool ShouldOffloadReportToStandbyWorker(const EXCEPTION_POINTERS *exception) noexcept
	{
		if (exception && exception->ExceptionRecord &&
			exception->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
			return true;
		ULONG_PTR lowLimit = 0;
		ULONG_PTR highLimit = 0;
		GetCurrentThreadStackLimits(&lowLimit, &highLimit);
		const ULONG_PTR currentSp = reinterpret_cast<ULONG_PTR>(&lowLimit);
		return lowLimit != 0 && currentSp > lowLimit && (currentSp - lowLimit) < 32768;
	}

	LONG WINAPI DX12CrashFilter(EXCEPTION_POINTERS *exception)
	{
		if (InterlockedCompareExchange(&gReportStarted, 1, 0) == 0) {
			const DWORD faultingThreadId = GetCurrentThreadId();
			bool dispatched = false;
			// On stack overflow (0xc00000fd) or low remaining stack (<32 KiB),
			// running WriteReport on the faulting thread faults inside CRT
			// formatting (vsnwprintf_s) before any log or dump reaches disk.
			// Offload the entire report to the pre-spawned standby worker stack.
			if (ShouldOffloadReportToStandbyWorker(exception) &&
				gStandbyWorkerReady.load(std::memory_order_acquire) &&
				gStandbyRequestEvent && gStandbyDoneEvent &&
				faultingThreadId != gStandbyWorkerThreadId.load(std::memory_order_acquire) &&
				InterlockedCompareExchange(&gStandbyWorkerBusy, 1, 0) == 0) {
				ResetEvent(gStandbyDoneEvent);
				gStandbyReportRequest.exception = exception;
				gStandbyReportRequest.faultingThreadId = faultingThreadId;
				gStandbyReportPending.store(true, std::memory_order_release);
				SetEvent(gStandbyRequestEvent);
				const DWORD wait = WaitForSingleObject(gStandbyDoneEvent, 20000);
				if (wait == WAIT_OBJECT_0)
					InterlockedExchange(&gStandbyWorkerBusy, 0);
				dispatched = true;
			}
			if (!dispatched)
				WriteReport(exception, faultingThreadId);
		}
		// The game's own crash handler (if any) was installed before us: it
		// still decides what happens to the process.
		if (gPreviousFilter)
			return gPreviousFilter(exception);
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// DX11-compatible [Logging] crash = 1 / crash = 2 legacy handler.
	LONG WINAPI DX12LegacyCrashFilter(EXCEPTION_POINTERS *exception)
	{
		LONG ret = EXCEPTION_CONTINUE_EXECUTION;

		// SOS beep pattern matching DX11 util.cpp
		Beep(250, 100); Beep(250, 100); Beep(250, 100);
		Beep(200, 300); Beep(200, 200); Beep(200, 200);
		Beep(250, 100); Beep(250, 100); Beep(250, 100);

		if (gLegacyLockReady.load(std::memory_order_acquire))
			EnterCriticalSection(&gLegacyCrashLock);

		const bool logIsFree = gLogQuiesce ? gLogQuiesce() : true;
		wchar_t directory[MAX_PATH] = {};
		if (logIsFree && ModuleDirectory(directory, ARRAYSIZE(directory))) {
			wchar_t logPath[MAX_PATH] = {};
			swprintf(logPath, ARRAYSIZE(logPath), L"%s\\d3d12_log.txt", directory);
			if (GetFileAttributesW(logPath) != INVALID_FILE_ATTRIBUTES) {
				if (_wsopen_s(&gLogFd, logPath,
						_O_WRONLY | _O_APPEND | _O_BINARY, _SH_DENYNO,
						_S_IREAD | _S_IWRITE) != 0)
					gLogFd = -1;
			}
		}

		Report("DX12LegacyCrash", "event=invoked,level=%d,threadId=%lu",
			gLegacyCrashLevel.load(std::memory_order_acquire), GetCurrentThreadId());

		if (exception) {
			unsigned recordIndex = 0;
			for (EXCEPTION_RECORD *record = exception->ExceptionRecord;
				record; record = record->ExceptionRecord, ++recordIndex) {
				char infoText[256] = {};
				size_t infoPos = 0;
				const DWORD paramCount = (record->NumberParameters <= EXCEPTION_MAXIMUM_PARAMETERS)
					? record->NumberParameters : EXCEPTION_MAXIMUM_PARAMETERS;
				for (DWORD p = 0; p < paramCount && infoPos + 24 < sizeof(infoText); ++p) {
					const int written = snprintf(infoText + infoPos, sizeof(infoText) - infoPos,
						"%s0x%llx", p ? "|" : "",
						static_cast<unsigned long long>(record->ExceptionInformation[p]));
					if (written > 0)
						infoPos += static_cast<size_t>(written);
				}
				Report("DX12LegacyCrashRecord",
					"record=%u,code=0x%08lx,flags=0x%lx,address=0x%llx,params=%lu,info=%s",
					recordIndex, record->ExceptionCode, record->ExceptionFlags,
					static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(record->ExceptionAddress)),
					record->NumberParameters, infoText);
			}
		}

		SYSTEMTIME now = {};
		GetLocalTime(&now);
		wchar_t dumpPath[MAX_PATH] = {};
		_snwprintf_s(dumpPath, _countof(dumpPath), _TRUNCATE,
			L"3DM-%04u%02u%02u%02u%02u%02u.dmp",
			now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);

		HANDLE fp = CreateFileW(dumpPath, GENERIC_WRITE, FILE_SHARE_READ,
			nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (fp != INVALID_HANDLE_VALUE) {
			MINIDUMP_EXCEPTION_INFORMATION dumpInfo = { GetCurrentThreadId(), exception, FALSE };
			const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
				fp, MiniDumpWithHandleData, exception ? &dumpInfo : nullptr, nullptr, nullptr);
			CloseHandle(fp);
			Report("DX12LegacyCrashDump", "file=%S,ok=%s", dumpPath, ok ? "true" : "false");
		} else {
			Report("DX12LegacyCrashDump", "file=%S,ok=false,error=%lu", dumpPath, GetLastError());
		}

		if (gLegacyCrashLevel.load(std::memory_order_acquire) == 2) {
			Report("DX12LegacyCrash",
				"interactive=ready,keys=Ctrl+Alt+Q(quit)|Ctrl+Alt+K(kill)|Ctrl+Alt+C(continue)|Ctrl+Alt+B(break)");
			for (;;) {
				Beep(500, 100);
				for (int i = 0; i < 50; ++i) {
					Sleep(100);
					if (GetAsyncKeyState(VK_CONTROL) < 0 && GetAsyncKeyState(VK_MENU) < 0) {
						if (GetAsyncKeyState('C') < 0) {
							Beep(1000, 100);
							ret = EXCEPTION_CONTINUE_EXECUTION;
							goto done;
						}
						if (GetAsyncKeyState('Q') < 0) {
							Beep(1000, 100);
							ret = EXCEPTION_EXECUTE_HANDLER;
							goto done;
						}
						if (GetAsyncKeyState('K') < 0) {
							Beep(1000, 100);
							ExitProcess(0x3D819070);
						}
						if (GetAsyncKeyState('B') < 0) {
							Beep(1000, 100);
							__debugbreak();
							goto done;
						}
					}
				}
			}
		}

	done:
		if (gLogFd >= 0) {
			_close(gLogFd);
			gLogFd = -1;
		}
		if (gLegacyLockReady.load(std::memory_order_acquire))
			LeaveCriticalSection(&gLegacyCrashLock);
		return ret;
	}
}

void DX12CrashReportInstall()
{
	if (gLegacyCrashLevel.load(std::memory_order_acquire) != 0)
		return;
	EnsureStandbyWorkerSpawned();
	if (gFilterInstalled.exchange(true, std::memory_order_acq_rel))
		return;
	HMODULE pinned = nullptr;
	GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
		reinterpret_cast<LPCWSTR>(&DX12CrashReportInstall), &pinned);
	gPreviousFilter = SetUnhandledExceptionFilter(DX12CrashFilter);
}

bool DX12CrashReportIsInstalled() noexcept
{
	return gFilterInstalled.load(std::memory_order_acquire);
}

bool DX12CrashReportHasStandbyWorker() noexcept
{
	return gStandbyWorkerReady.load(std::memory_order_acquire);
}

uint64_t DX12CrashReportStandbyDumpCount() noexcept
{
	return gStandbyDumpCount.load(std::memory_order_acquire);
}

void DX12CrashReportShutdownStandbyWorker() noexcept
{
	HANDLE thread = nullptr;
	HANDLE reqEvent = nullptr;
	AcquireSRWLockExclusive(&gStandbyWorkerLock);
	gStandbyWorkerStop.store(true, std::memory_order_release);
	gStandbyWorkerReady.store(false, std::memory_order_release);
	thread = gStandbyWorkerThread;
	reqEvent = gStandbyRequestEvent;
	ReleaseSRWLockExclusive(&gStandbyWorkerLock);

	if (reqEvent)
		SetEvent(reqEvent);
	bool joined = true;
	if (thread)
		joined = (WaitForSingleObject(thread, 2000) == WAIT_OBJECT_0);

	HANDLE closeThread = nullptr;
	HANDLE closeReq = nullptr;
	HANDLE closeDone = nullptr;
	AcquireSRWLockExclusive(&gStandbyWorkerLock);
	if (joined) {
		closeThread = gStandbyWorkerThread;
		gStandbyWorkerThread = nullptr;
		closeReq = gStandbyRequestEvent;
		gStandbyRequestEvent = nullptr;
		closeDone = gStandbyDoneEvent;
		gStandbyDoneEvent = nullptr;
	}
	ReleaseSRWLockExclusive(&gStandbyWorkerLock);

	if (closeThread)
		CloseHandle(closeThread);
	if (closeReq)
		CloseHandle(closeReq);
	if (closeDone)
		CloseHandle(closeDone);
}

void DX12CrashReportInstallLegacy(int level)
{
	if (level == 0)
		return;
	if (!gLegacyLockReady.exchange(true, std::memory_order_acq_rel))
		InitializeCriticalSection(&gLegacyCrashLock);
	gLegacyCrashLevel.store(level, std::memory_order_release);
	gFilterInstalled.store(false, std::memory_order_release);
	HMODULE pinned = nullptr;
	GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
		reinterpret_cast<LPCWSTR>(&DX12CrashReportInstallLegacy), &pinned);
	EnsureStandbyWorkerSpawned();
	SetErrorMode(SEM_FAILCRITICALERRORS);
	LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(DX12LegacyCrashFilter);
	if (prev != DX12LegacyCrashFilter && prev != DX12CrashFilter)
		gPreviousFilter = prev;
}

int DX12CrashReportLegacyLevel() noexcept
{
	return gLegacyCrashLevel.load(std::memory_order_acquire);
}

void DX12CrashReportUninstallLegacy() noexcept
{
	if (gLegacyCrashLevel.exchange(0, std::memory_order_acq_rel) != 0)
		SetUnhandledExceptionFilter(gPreviousFilter);
}

void DX12CrashReportResetLegacyForTests() noexcept
{
	DX12CrashReportUninstallLegacy();
}

void DX12CrashReportSetLogQuiesce(bool (*quiesce)())
{
	gLogQuiesce = quiesce;
}

bool DX12CrashReportResolveDumpDirectory(
	const wchar_t *preferredBaseDir, wchar_t *outDir, size_t capacity)
{
	return ResolveCrashDumpDirectoryInternal(preferredBaseDir, outDir, capacity);
}

bool DX12CrashReportWriteMinidumpToDirectory(
	const wchar_t *preferredBaseDir, wchar_t *outDumpPath, size_t outDumpPathCapacity)
{
	wchar_t dumpDir[MAX_PATH] = {};
	if (!ResolveCrashDumpDirectoryInternal(preferredBaseDir, dumpDir, ARRAYSIZE(dumpDir)))
		return false;
	SYSTEMTIME now = {};
	GetLocalTime(&now);
	wchar_t stamp[48] = {};
	_snwprintf_s(stamp, _countof(stamp), _TRUNCATE, L"%04u%02u%02u-%02u%02u%02u-%03u",
		now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
	CrashDumpWorkerParams params;
	params.exception = nullptr;
	params.faultingThreadId = GetCurrentThreadId();
	params.directory = dumpDir;
	params.stamp = stamp;
	params.includeCodeCallback = false;
	params.reportEvents = false;
	const bool ok = WriteDumpOnWorkerThread(&params);
	if (ok && outDumpPath && outDumpPathCapacity > 0)
		wcsncpy_s(outDumpPath, outDumpPathCapacity, params.outputPath, _TRUNCATE);
	return ok;
}

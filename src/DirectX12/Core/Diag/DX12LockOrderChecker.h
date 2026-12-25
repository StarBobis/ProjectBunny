#pragma once

// Lock-order dependency / cycle detector gated on [Logging] debug_locks.
// Zero hot-path cost when disabled (single relaxed atomic check).
// Detects direct AB-BA and transitive A -> B -> ... -> A lock inversions.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct DX12LockHeldEntry
{
	const void *lock = nullptr;
	const char *name = nullptr;
	uint32_t count = 1;
};

struct DX12LockThreadStack
{
	static constexpr size_t kMaxDepth = 32;
	DX12LockHeldEntry entries[kMaxDepth] = {};
	size_t depth = 0;
	const void *hintLock = nullptr;
	const char *hintName = nullptr;
	bool inChecker = false;
};

class DX12LockCheckerReentryGuard
{
public:
	explicit DX12LockCheckerReentryGuard(DX12LockThreadStack &stack) noexcept
		: mStack(stack), mEntered(!stack.inChecker)
	{
		if (mEntered)
			mStack.inChecker = true;
	}

	~DX12LockCheckerReentryGuard() noexcept
	{
		if (mEntered)
			mStack.inChecker = false;
	}

	bool Entered() const noexcept { return mEntered; }

	DX12LockCheckerReentryGuard(const DX12LockCheckerReentryGuard &) = delete;
	DX12LockCheckerReentryGuard &operator=(const DX12LockCheckerReentryGuard &) = delete;

private:
	DX12LockThreadStack &mStack;
	bool mEntered = false;
};

struct DX12LockGraphEdge
{
	const void *target = nullptr;
	std::string targetName;
};

class DX12LockOrderChecker
{
public:
	using WarningCallback = void (*)(const char *message);
	using AcquireSrwFn = VOID (WINAPI *)(PSRWLOCK);
	using TryAcquireSrwFn = BOOLEAN (WINAPI *)(PSRWLOCK);
	using ReleaseSrwFn = VOID (WINAPI *)(PSRWLOCK);
	using EnterCsFn = VOID (WINAPI *)(LPCRITICAL_SECTION);
	using TryEnterCsFn = BOOL (WINAPI *)(LPCRITICAL_SECTION);
	using LeaveCsFn = VOID (WINAPI *)(LPCRITICAL_SECTION);
	using DeleteCsFn = VOID (WINAPI *)(LPCRITICAL_SECTION);

	static void SetEnabled(bool enabled) noexcept
	{
		if (enabled)
			InstallSelfModuleHooksOnce();
		sEnabled.store(enabled, std::memory_order_release);
	}

	static bool IsEnabled() noexcept
	{
		return sEnabled.load(std::memory_order_relaxed);
	}

	static bool SelfModuleHooksInstalled() noexcept
	{
		return sHooksInstalled.load(std::memory_order_acquire);
	}

	static bool CriticalSectionHooksInstalled() noexcept
	{
		return sCsHooksInstalled.load(std::memory_order_acquire);
	}

	static void SetBreakOnCycleWhenDebuggerAttached(bool enabled) noexcept
	{
		sBreakOnCycle.store(enabled, std::memory_order_release);
	}

	static bool BreakOnCycleWhenDebuggerAttached() noexcept
	{
		return sBreakOnCycle.load(std::memory_order_acquire);
	}

	static uint64_t BreakOnCycleEligibleCount() noexcept
	{
		return sBreakEligibleCount.load(std::memory_order_acquire);
	}

	static void HintNextLockName(const void *lock, const char *name) noexcept
	{
		if (!lock || !name || !name[0] || !sEnabled.load(std::memory_order_relaxed))
			return;
		DX12LockThreadStack &stack = ThreadStack();
		stack.hintLock = lock;
		stack.hintName = name;
	}

	static void SetWarningCallback(WarningCallback callback) noexcept
	{
		sWarningCallback.store(callback, std::memory_order_release);
	}

	static void RawAcquireShared(SRWLOCK *lock) noexcept
	{
		(sOrigAcquireShared ? sOrigAcquireShared : &::AcquireSRWLockShared)(lock);
	}

	static void RawAcquireExclusive(SRWLOCK *lock) noexcept
	{
		(sOrigAcquireExclusive ? sOrigAcquireExclusive : &::AcquireSRWLockExclusive)(lock);
	}

	static BOOLEAN RawTryAcquireShared(SRWLOCK *lock) noexcept
	{
		return (sOrigTryAcquireShared ? sOrigTryAcquireShared : &::TryAcquireSRWLockShared)(lock);
	}

	static BOOLEAN RawTryAcquireExclusive(SRWLOCK *lock) noexcept
	{
		return (sOrigTryAcquireExclusive ? sOrigTryAcquireExclusive : &::TryAcquireSRWLockExclusive)(lock);
	}

	static void RawReleaseShared(SRWLOCK *lock) noexcept
	{
		(sOrigReleaseShared ? sOrigReleaseShared : &::ReleaseSRWLockShared)(lock);
	}

	static void RawReleaseExclusive(SRWLOCK *lock) noexcept
	{
		(sOrigReleaseExclusive ? sOrigReleaseExclusive : &::ReleaseSRWLockExclusive)(lock);
	}

	static void RawEnterCriticalSection(LPCRITICAL_SECTION lock) noexcept
	{
		(sOrigEnterCs ? sOrigEnterCs : &::EnterCriticalSection)(lock);
	}

	static BOOL RawTryEnterCriticalSection(LPCRITICAL_SECTION lock) noexcept
	{
		return (sOrigTryEnterCs ? sOrigTryEnterCs : &::TryEnterCriticalSection)(lock);
	}

	static void RawLeaveCriticalSection(LPCRITICAL_SECTION lock) noexcept
	{
		(sOrigLeaveCs ? sOrigLeaveCs : &::LeaveCriticalSection)(lock);
	}

	static void RawDeleteCriticalSection(LPCRITICAL_SECTION lock) noexcept
	{
		(sOrigDeleteCs ? sOrigDeleteCs : &::DeleteCriticalSection)(lock);
	}

	static void Reset()
	{
		DX12LockThreadStack &stack = ThreadStack();
		DX12LockCheckerReentryGuard guard(stack);
		if (!guard.Entered())
			return;
		RawAcquireExclusive(&sGraphLock);
		sGraph.clear();
		sEdgeStacks.clear();
		sNames.clear();
		sReportedPairs.clear();
		sLastCycle.clear();
		sLastCycleBacktrace.clear();
		sCycleCount.store(0, std::memory_order_relaxed);
		sBreakEligibleCount.store(0, std::memory_order_relaxed);
		RawReleaseExclusive(&sGraphLock);
		stack.depth = 0;
		stack.hintLock = nullptr;
		stack.hintName = nullptr;
	}

	static uint64_t CycleCount() noexcept
	{
		return sCycleCount.load(std::memory_order_relaxed);
	}

	static std::string LastCycle()
	{
		DX12LockThreadStack &stack = ThreadStack();
		DX12LockCheckerReentryGuard guard(stack);
		if (!guard.Entered())
			return {};
		RawAcquireShared(&sGraphLock);
		std::string copy = sLastCycle;
		RawReleaseShared(&sGraphLock);
		return copy;
	}

	static std::string LastCycleBacktrace()
	{
		DX12LockThreadStack &stack = ThreadStack();
		DX12LockCheckerReentryGuard guard(stack);
		if (!guard.Entered())
			return {};
		RawAcquireShared(&sGraphLock);
		std::string copy = sLastCycleBacktrace;
		RawReleaseShared(&sGraphLock);
		return copy;
	}

	// Non-blocking TryEnter/TryAcquire cannot deadlock: record the lock on the
	// thread's held stack so subsequent blocking acquires while holding it are
	// still tracked, without adding a dependency edge or flagging a cycle.
	static void OnTryAcquire(const void *lock, const char *name = nullptr) noexcept
	{
		if (!lock || lock == &sGraphLock || !sEnabled.load(std::memory_order_relaxed))
			return;
		DX12LockThreadStack &stack = ThreadStack();
		if (stack.inChecker)
			return;
		DX12LockCheckerReentryGuard guard(stack);
		if ((!name || !name[0]) && stack.hintLock == lock)
			name = stack.hintName;
		if (stack.hintLock == lock) {
			stack.hintLock = nullptr;
			stack.hintName = nullptr;
		}
		for (size_t i = 0; i < stack.depth; ++i) {
			if (stack.entries[i].lock == lock) {
				++stack.entries[i].count;
				if ((!stack.entries[i].name || !stack.entries[i].name[0]) && name && name[0])
					stack.entries[i].name = name;
				return;
			}
		}
		if (stack.depth < DX12LockThreadStack::kMaxDepth) {
			stack.entries[stack.depth].lock = lock;
			stack.entries[stack.depth].name = name;
			stack.entries[stack.depth].count = 1;
			++stack.depth;
		}
	}

	static std::string FormatHeldStackLocked(const DX12LockThreadStack &stack, const void *acquiring, const char *acquiringName)
	{
		std::string result;
		for (size_t i = 0; i < stack.depth; ++i) {
			if (i > 0)
				result += " -> ";
			result += NameLocked(stack.entries[i].lock, stack.entries[i].name);
		}
		if (acquiring) {
			if (!result.empty())
				result += " -> ";
			result += NameLocked(acquiring, acquiringName);
		}
		return result;
	}

	static bool OnAcquire(const void *lock, const char *name = nullptr)
	{
		if (!lock || lock == &sGraphLock || !sEnabled.load(std::memory_order_relaxed))
			return true;

		DX12LockThreadStack &stack = ThreadStack();
		if (stack.inChecker)
			return true;
		DX12LockCheckerReentryGuard guard(stack);

		if ((!name || !name[0]) && stack.hintLock == lock)
			name = stack.hintName;
		if (stack.hintLock == lock) {
			stack.hintLock = nullptr;
			stack.hintName = nullptr;
		}

		for (size_t i = 0; i < stack.depth; ++i) {
			if (stack.entries[i].lock == lock) {
				++stack.entries[i].count;
				if ((!stack.entries[i].name || !stack.entries[i].name[0]) && name && name[0])
					stack.entries[i].name = name;
				return true;
			}
		}

		bool cycleFound = false;
		std::string cycleMessage;

		if (stack.depth > 0) {
			RawAcquireExclusive(&sGraphLock);
			if (name && name[0])
				sNames[lock] = name;

			const std::string currentStackDesc = FormatHeldStackLocked(stack, lock, name);
			for (size_t i = 0; i < stack.depth; ++i) {
				const void *held = stack.entries[i].lock;
				if (stack.entries[i].name && stack.entries[i].name[0])
					sNames.try_emplace(held, stack.entries[i].name);

				if (HasPathLocked(lock, held)) {
					cycleFound = true;
					sCycleCount.fetch_add(1, std::memory_order_relaxed);
					if (sReportedPairs[held].insert(lock).second || sLastCycle.empty()) {
						cycleMessage = "Lock-order inversion: acquiring " +
							NameLocked(lock, name) + " while holding " +
							NameLocked(held, stack.entries[i].name) +
							" [current: " + currentStackDesc + "]";
						auto prevIt = sEdgeStacks.find({ lock, held });
						if (prevIt != sEdgeStacks.end() && !prevIt->second.empty())
							cycleMessage += " [previous: " + prevIt->second + "]";
						sLastCycle = cycleMessage;
					}
				} else {
					auto &edges = sGraph[held];
					if (std::find(edges.begin(), edges.end(), lock) == edges.end()) {
						edges.push_back(lock);
						sEdgeStacks.try_emplace({ held, lock }, currentStackDesc);
					}
				}
			}
			RawReleaseExclusive(&sGraphLock);
		}

		if (stack.depth < DX12LockThreadStack::kMaxDepth) {
			stack.entries[stack.depth].lock = lock;
			stack.entries[stack.depth].name = name;
			stack.entries[stack.depth].count = 1;
			++stack.depth;
		}

		if (cycleFound && !cycleMessage.empty()) {
			const std::string backtrace = CaptureBacktrace();
			RawAcquireExclusive(&sGraphLock);
			sLastCycleBacktrace = backtrace;
			RawReleaseExclusive(&sGraphLock);
			if (WarningCallback cb = sWarningCallback.load(std::memory_order_acquire))
				cb(cycleMessage.c_str());
			sBreakEligibleCount.fetch_add(1, std::memory_order_acq_rel);
			if (sBreakOnCycle.load(std::memory_order_acquire) && IsDebuggerPresent())
				__debugbreak();
		}
		return !cycleFound;
	}

	static void OnDelete(const void *lock) noexcept
	{
		if (!lock || lock == &sGraphLock)
			return;
		DX12LockThreadStack &stack = ThreadStack();
		if (stack.inChecker)
			return;
		DX12LockCheckerReentryGuard guard(stack);
		OnReleaseAll(stack, lock);
		if (!sEnabled.load(std::memory_order_relaxed))
			return;
		RawAcquireExclusive(&sGraphLock);
		sGraph.erase(lock);
		for (auto &kv : sGraph) {
			auto &edges = kv.second;
			edges.erase(std::remove(edges.begin(), edges.end(), lock), edges.end());
		}
		for (auto it = sEdgeStacks.begin(); it != sEdgeStacks.end(); ) {
			if (it->first.first == lock || it->first.second == lock)
				it = sEdgeStacks.erase(it);
			else
				++it;
		}
		sNames.erase(lock);
		sReportedPairs.erase(lock);
		for (auto &kv : sReportedPairs)
			kv.second.erase(lock);
		RawReleaseExclusive(&sGraphLock);
	}

	static void OnRelease(const void *lock) noexcept
	{
		if (!lock || lock == &sGraphLock)
			return;
		DX12LockThreadStack &stack = ThreadStack();
		if (stack.inChecker || stack.depth == 0)
			return;
		for (size_t i = stack.depth; i-- > 0;) {
			if (stack.entries[i].lock == lock) {
				if (stack.entries[i].count > 1) {
					--stack.entries[i].count;
					return;
				}
				for (size_t j = i + 1; j < stack.depth; ++j)
					stack.entries[j - 1] = stack.entries[j];
				--stack.depth;
				return;
			}
		}
	}

private:
	static VOID WINAPI HookAcquireShared(PSRWLOCK lock)
	{
		OnAcquire(lock);
		RawAcquireShared(lock);
	}

	static VOID WINAPI HookAcquireExclusive(PSRWLOCK lock)
	{
		OnAcquire(lock);
		RawAcquireExclusive(lock);
	}

	static BOOLEAN WINAPI HookTryAcquireShared(PSRWLOCK lock)
	{
		const BOOLEAN acquired = RawTryAcquireShared(lock);
		if (acquired)
			OnTryAcquire(lock);
		return acquired;
	}

	static BOOLEAN WINAPI HookTryAcquireExclusive(PSRWLOCK lock)
	{
		const BOOLEAN acquired = RawTryAcquireExclusive(lock);
		if (acquired)
			OnTryAcquire(lock);
		return acquired;
	}

	static VOID WINAPI HookReleaseShared(PSRWLOCK lock)
	{
		RawReleaseShared(lock);
		OnRelease(lock);
	}

	static VOID WINAPI HookReleaseExclusive(PSRWLOCK lock)
	{
		RawReleaseExclusive(lock);
		OnRelease(lock);
	}

	static VOID WINAPI HookEnterCriticalSection(LPCRITICAL_SECTION lock)
	{
		OnAcquire(lock);
		RawEnterCriticalSection(lock);
	}

	static BOOL WINAPI HookTryEnterCriticalSection(LPCRITICAL_SECTION lock)
	{
		const BOOL acquired = RawTryEnterCriticalSection(lock);
		if (acquired)
			OnTryAcquire(lock);
		return acquired;
	}

	static VOID WINAPI HookLeaveCriticalSection(LPCRITICAL_SECTION lock)
	{
		RawLeaveCriticalSection(lock);
		OnRelease(lock);
	}

	static VOID WINAPI HookDeleteCriticalSection(LPCRITICAL_SECTION lock)
	{
		OnDelete(lock);
		RawDeleteCriticalSection(lock);
	}

	static bool IsLockImportDll(const char *name) noexcept
	{
		if (!name)
			return false;
		return _stricmp(name, "kernel32.dll") == 0 ||
			_stricmp(name, "ntdll.dll") == 0 ||
			_strnicmp(name, "api-ms-win-core-synch-", 22) == 0;
	}

	static void OnReleaseAll(DX12LockThreadStack &stack, const void *lock) noexcept
	{
		if (stack.hintLock == lock) {
			stack.hintLock = nullptr;
			stack.hintName = nullptr;
		}
		for (size_t i = stack.depth; i-- > 0;) {
			if (stack.entries[i].lock == lock) {
				for (size_t j = i + 1; j < stack.depth; ++j)
					stack.entries[j - 1] = stack.entries[j];
				--stack.depth;
			}
		}
	}

	static std::string CaptureBacktrace()
	{
		void *frames[32] = {};
		const USHORT count = CaptureStackBackTrace(1, static_cast<DWORD>(std::size(frames)), frames, nullptr);
		std::string out;
		out.reserve(count * 48);
		for (USHORT i = 0; i < count; ++i) {
			if (i > 0)
				out += "; ";
			HMODULE mod = nullptr;
			char modPath[MAX_PATH] = {};
			if (GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(frames[i]), &mod) &&
				mod &&
				GetModuleFileNameA(mod, modPath, ARRAYSIZE(modPath)) > 0) {
				const char *baseName = modPath;
				for (const char *p = modPath; *p; ++p) {
					if (*p == '\\' || *p == '/')
						baseName = p + 1;
				}
				const uintptr_t offset =
					reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(mod);
				char buf[MAX_PATH + 32] = {};
				snprintf(buf, sizeof(buf), "%s+0x%llx", baseName, static_cast<unsigned long long>(offset));
				out += buf;
			} else {
				char buf[32] = {};
				snprintf(buf, sizeof(buf), "0x%p", frames[i]);
				out += buf;
			}
		}
		return out;
	}

	static void InstallSelfModuleHooksOnce() noexcept
	{
		if (sHooksInstalled.load(std::memory_order_acquire))
			return;
		DX12LockThreadStack &stack = ThreadStack();
		DX12LockCheckerReentryGuard guard(stack);
		if (!guard.Entered())
			return;
		RawAcquireExclusive(&sHookInitLock);
		if (sHooksInstalled.load(std::memory_order_relaxed)) {
			RawReleaseExclusive(&sHookInitLock);
			return;
		}
		HMODULE self = nullptr;
		if (!GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&DX12LockOrderChecker::SetEnabled), &self) || !self) {
			RawReleaseExclusive(&sHookInitLock);
			return;
		}
		BYTE *base = reinterpret_cast<BYTE *>(self);
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
			RawReleaseExclusive(&sHookInitLock);
			return;
		}
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE ||
			nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
			nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) {
			RawReleaseExclusive(&sHookInitLock);
			return;
		}
		const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
		const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!dir.VirtualAddress || dir.VirtualAddress >= imageSize || dir.Size > imageSize - dir.VirtualAddress) {
			RawReleaseExclusive(&sHookInitLock);
			return;
		}

		bool patchedAny = false;
		bool patchedCs = false;
		const auto *imports = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress);
		const size_t maxDescriptors = dir.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
		for (size_t i = 0; i < maxDescriptors && imports[i].Name; ++i) {
			const auto &entry = imports[i];
			if (entry.Name >= imageSize || !entry.OriginalFirstThunk || !entry.FirstThunk)
				continue;
			const char *dllName = reinterpret_cast<const char *>(base + entry.Name);
			if (!IsLockImportDll(dllName))
				continue;
			for (size_t idx = 0; ; ++idx) {
				const size_t off = idx * sizeof(IMAGE_THUNK_DATA64);
				if (entry.OriginalFirstThunk >= imageSize || off + sizeof(IMAGE_THUNK_DATA64) > imageSize - entry.OriginalFirstThunk ||
					entry.FirstThunk >= imageSize || off + sizeof(IMAGE_THUNK_DATA64) > imageSize - entry.FirstThunk)
					break;
				const auto *lookup = reinterpret_cast<const IMAGE_THUNK_DATA64 *>(base + entry.OriginalFirstThunk + off);
				const ULONGLONG data = lookup->u1.AddressOfData;
				if (!data)
					break;
				if (IMAGE_SNAP_BY_ORDINAL64(data))
					continue;
				const DWORD nameRva = static_cast<DWORD>(data) + sizeof(WORD);
				if (nameRva >= imageSize)
					continue;
				const char *fnName = reinterpret_cast<const char *>(base + nameRva);
				void **slot = reinterpret_cast<void **>(base + entry.FirstThunk + off);
				void *replacement = nullptr;
				bool isCsEntry = false;
				if (strcmp(fnName, "AcquireSRWLockShared") == 0) {
					if (!sOrigAcquireShared)
						sOrigAcquireShared = reinterpret_cast<AcquireSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookAcquireShared);
				} else if (strcmp(fnName, "AcquireSRWLockExclusive") == 0) {
					if (!sOrigAcquireExclusive)
						sOrigAcquireExclusive = reinterpret_cast<AcquireSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookAcquireExclusive);
				} else if (strcmp(fnName, "TryAcquireSRWLockShared") == 0) {
					if (!sOrigTryAcquireShared)
						sOrigTryAcquireShared = reinterpret_cast<TryAcquireSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookTryAcquireShared);
				} else if (strcmp(fnName, "TryAcquireSRWLockExclusive") == 0) {
					if (!sOrigTryAcquireExclusive)
						sOrigTryAcquireExclusive = reinterpret_cast<TryAcquireSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookTryAcquireExclusive);
				} else if (strcmp(fnName, "ReleaseSRWLockShared") == 0) {
					if (!sOrigReleaseShared)
						sOrigReleaseShared = reinterpret_cast<ReleaseSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookReleaseShared);
				} else if (strcmp(fnName, "ReleaseSRWLockExclusive") == 0) {
					if (!sOrigReleaseExclusive)
						sOrigReleaseExclusive = reinterpret_cast<ReleaseSrwFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookReleaseExclusive);
				} else if (strcmp(fnName, "EnterCriticalSection") == 0 ||
					strcmp(fnName, "RtlEnterCriticalSection") == 0) {
					if (!sOrigEnterCs)
						sOrigEnterCs = reinterpret_cast<EnterCsFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookEnterCriticalSection);
					isCsEntry = true;
				} else if (strcmp(fnName, "TryEnterCriticalSection") == 0 ||
					strcmp(fnName, "RtlTryEnterCriticalSection") == 0) {
					if (!sOrigTryEnterCs)
						sOrigTryEnterCs = reinterpret_cast<TryEnterCsFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookTryEnterCriticalSection);
					isCsEntry = true;
				} else if (strcmp(fnName, "LeaveCriticalSection") == 0 ||
					strcmp(fnName, "RtlLeaveCriticalSection") == 0) {
					if (!sOrigLeaveCs)
						sOrigLeaveCs = reinterpret_cast<LeaveCsFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookLeaveCriticalSection);
					isCsEntry = true;
				} else if (strcmp(fnName, "DeleteCriticalSection") == 0 ||
					strcmp(fnName, "RtlDeleteCriticalSection") == 0) {
					if (!sOrigDeleteCs)
						sOrigDeleteCs = reinterpret_cast<DeleteCsFn>(*slot);
					replacement = reinterpret_cast<void *>(&HookDeleteCriticalSection);
					isCsEntry = true;
				}
				if (!replacement || *slot == replacement)
					continue;
				DWORD oldProtect = 0;
				if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldProtect)) {
					*slot = replacement;
					DWORD ignored = 0;
					VirtualProtect(slot, sizeof(void *), oldProtect, &ignored);
					patchedAny = true;
					if (isCsEntry)
						patchedCs = true;
				}
			}
		}
		if (patchedAny)
			sHooksInstalled.store(true, std::memory_order_release);
		if (patchedCs)
			sCsHooksInstalled.store(true, std::memory_order_release);
		RawReleaseExclusive(&sHookInitLock);
	}

	static DX12LockThreadStack &ThreadStack() noexcept
	{
		static thread_local DX12LockThreadStack stack;
		return stack;
	}

	static std::string NameLocked(const void *lock, const char *fallback)
	{
		if (fallback && fallback[0])
			return fallback;
		auto it = sNames.find(lock);
		if (it != sNames.end() && !it->second.empty())
			return it->second;
		char buf[32] = {};
		snprintf(buf, sizeof(buf), "0x%p", lock);
		return buf;
	}

	static bool HasPathLocked(const void *from, const void *target)
	{
		if (from == target)
			return true;
		std::vector<const void *> worklist;
		std::unordered_set<const void *> visited;
		worklist.push_back(from);
		visited.insert(from);
		while (!worklist.empty()) {
			const void *current = worklist.back();
			worklist.pop_back();
			auto it = sGraph.find(current);
			if (it == sGraph.end())
				continue;
			for (const void *next : it->second) {
				if (next == target)
					return true;
				if (visited.insert(next).second)
					worklist.push_back(next);
			}
		}
		return false;
	}

	inline static std::atomic<bool> sEnabled{ false };
	inline static std::atomic<bool> sHooksInstalled{ false };
	inline static std::atomic<bool> sCsHooksInstalled{ false };
	inline static std::atomic<bool> sBreakOnCycle{ true };
	inline static std::atomic<uint64_t> sCycleCount{ 0 };
	inline static std::atomic<uint64_t> sBreakEligibleCount{ 0 };
	inline static std::atomic<WarningCallback> sWarningCallback{ nullptr };
	inline static SRWLOCK sGraphLock = SRWLOCK_INIT;
	inline static SRWLOCK sHookInitLock = SRWLOCK_INIT;
	inline static AcquireSrwFn sOrigAcquireShared = nullptr;
	inline static AcquireSrwFn sOrigAcquireExclusive = nullptr;
	inline static TryAcquireSrwFn sOrigTryAcquireShared = nullptr;
	inline static TryAcquireSrwFn sOrigTryAcquireExclusive = nullptr;
	inline static ReleaseSrwFn sOrigReleaseShared = nullptr;
	inline static ReleaseSrwFn sOrigReleaseExclusive = nullptr;
	inline static EnterCsFn sOrigEnterCs = nullptr;
	inline static TryEnterCsFn sOrigTryEnterCs = nullptr;
	inline static LeaveCsFn sOrigLeaveCs = nullptr;
	inline static DeleteCsFn sOrigDeleteCs = nullptr;
	inline static std::unordered_map<const void *, std::vector<const void *>> sGraph;
	inline static std::map<std::pair<const void *, const void *>, std::string> sEdgeStacks;
	inline static std::unordered_map<const void *, std::string> sNames;
	inline static std::unordered_map<const void *, std::unordered_set<const void *>> sReportedPairs;
	inline static std::string sLastCycle;
	inline static std::string sLastCycleBacktrace;
};

class DX12ScopedSrwSharedLock
{
public:
	DX12ScopedSrwSharedLock(SRWLOCK *lock, const char *name = nullptr) noexcept
		: mLock(lock)
	{
		if (mLock) {
			DX12LockOrderChecker::OnAcquire(mLock, name);
			DX12LockOrderChecker::RawAcquireShared(mLock);
		}
	}

	~DX12ScopedSrwSharedLock() noexcept
	{
		if (mLock) {
			DX12LockOrderChecker::RawReleaseShared(mLock);
			DX12LockOrderChecker::OnRelease(mLock);
		}
	}

	DX12ScopedSrwSharedLock(const DX12ScopedSrwSharedLock &) = delete;
	DX12ScopedSrwSharedLock &operator=(const DX12ScopedSrwSharedLock &) = delete;

private:
	SRWLOCK *mLock = nullptr;
};

class DX12ScopedSrwExclusiveLock
{
public:
	DX12ScopedSrwExclusiveLock(SRWLOCK *lock, const char *name = nullptr) noexcept
		: mLock(lock)
	{
		if (mLock) {
			DX12LockOrderChecker::OnAcquire(mLock, name);
			DX12LockOrderChecker::RawAcquireExclusive(mLock);
		}
	}

	~DX12ScopedSrwExclusiveLock() noexcept
	{
		if (mLock) {
			DX12LockOrderChecker::RawReleaseExclusive(mLock);
			DX12LockOrderChecker::OnRelease(mLock);
		}
	}

	DX12ScopedSrwExclusiveLock(const DX12ScopedSrwExclusiveLock &) = delete;
	DX12ScopedSrwExclusiveLock &operator=(const DX12ScopedSrwExclusiveLock &) = delete;

private:
	SRWLOCK *mLock = nullptr;
};

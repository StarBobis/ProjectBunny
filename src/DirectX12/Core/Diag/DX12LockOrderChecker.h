#pragma once

// Lock-order dependency / cycle detector gated on [Logging] debug_locks.
// Zero hot-path cost when disabled (single relaxed atomic check).
// Detects direct AB-BA and transitive A -> B -> ... -> A lock inversions.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct DX12LockHeldEntry
{
	const void *lock = nullptr;
	const char *name = nullptr;
};

struct DX12LockThreadStack
{
	static constexpr size_t kMaxDepth = 32;
	DX12LockHeldEntry entries[kMaxDepth] = {};
	size_t depth = 0;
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

	static void SetEnabled(bool enabled) noexcept
	{
		sEnabled.store(enabled, std::memory_order_relaxed);
	}

	static bool IsEnabled() noexcept
	{
		return sEnabled.load(std::memory_order_relaxed);
	}

	static void SetWarningCallback(WarningCallback callback) noexcept
	{
		sWarningCallback.store(callback, std::memory_order_release);
	}

	static void Reset()
	{
		AcquireSRWLockExclusive(&sGraphLock);
		sGraph.clear();
		sNames.clear();
		sReportedPairs.clear();
		sLastCycle.clear();
		sCycleCount.store(0, std::memory_order_relaxed);
		ReleaseSRWLockExclusive(&sGraphLock);
		ThreadStack().depth = 0;
	}

	static uint64_t CycleCount() noexcept
	{
		return sCycleCount.load(std::memory_order_relaxed);
	}

	static std::string LastCycle()
	{
		AcquireSRWLockShared(&sGraphLock);
		std::string copy = sLastCycle;
		ReleaseSRWLockShared(&sGraphLock);
		return copy;
	}

	static bool OnAcquire(const void *lock, const char *name = nullptr)
	{
		if (!lock || !sEnabled.load(std::memory_order_relaxed))
			return true;

		DX12LockThreadStack &stack = ThreadStack();
		for (size_t i = 0; i < stack.depth; ++i) {
			if (stack.entries[i].lock == lock)
				return true;
		}

		bool cycleFound = false;
		std::string cycleMessage;

		if (stack.depth > 0) {
			AcquireSRWLockExclusive(&sGraphLock);
			if (name && name[0])
				sNames[lock] = name;

			for (size_t i = 0; i < stack.depth; ++i) {
				const void *held = stack.entries[i].lock;
				if (stack.entries[i].name && stack.entries[i].name[0])
					sNames.try_emplace(held, stack.entries[i].name);

				if (HasPathLocked(lock, held)) {
					cycleFound = true;
					sCycleCount.fetch_add(1, std::memory_order_relaxed);
					const uint64_t pairKey = MixPair(held, lock);
					if (sReportedPairs.insert(pairKey).second || sLastCycle.empty()) {
						cycleMessage = "Lock-order inversion: acquiring " +
							NameLocked(lock, name) + " while holding " +
							NameLocked(held, stack.entries[i].name);
						sLastCycle = cycleMessage;
					}
				} else {
					auto &edges = sGraph[held];
					if (std::find(edges.begin(), edges.end(), lock) == edges.end())
						edges.push_back(lock);
				}
			}
			ReleaseSRWLockExclusive(&sGraphLock);
		} else if (name && name[0]) {
			AcquireSRWLockExclusive(&sGraphLock);
			sNames.try_emplace(lock, name);
			ReleaseSRWLockExclusive(&sGraphLock);
		}

		if (stack.depth < DX12LockThreadStack::kMaxDepth) {
			stack.entries[stack.depth].lock = lock;
			stack.entries[stack.depth].name = name;
			++stack.depth;
		}

		if (cycleFound && !cycleMessage.empty()) {
			if (WarningCallback cb = sWarningCallback.load(std::memory_order_acquire))
				cb(cycleMessage.c_str());
		}
		return !cycleFound;
	}

	static void OnRelease(const void *lock) noexcept
	{
		if (!lock)
			return;
		DX12LockThreadStack &stack = ThreadStack();
		if (stack.depth == 0)
			return;
		for (size_t i = stack.depth; i-- > 0;) {
			if (stack.entries[i].lock == lock) {
				for (size_t j = i + 1; j < stack.depth; ++j)
					stack.entries[j - 1] = stack.entries[j];
				--stack.depth;
				return;
			}
		}
	}

private:
	static DX12LockThreadStack &ThreadStack() noexcept
	{
		static thread_local DX12LockThreadStack stack;
		return stack;
	}

	static uint64_t MixPair(const void *a, const void *b) noexcept
	{
		const uint64_t ha = reinterpret_cast<uintptr_t>(a);
		const uint64_t hb = reinterpret_cast<uintptr_t>(b);
		return ha ^ (hb * 0x9e3779b97f4a7c15ull + (ha << 6) + (ha >> 2));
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
	inline static std::atomic<uint64_t> sCycleCount{ 0 };
	inline static std::atomic<WarningCallback> sWarningCallback{ nullptr };
	inline static SRWLOCK sGraphLock = SRWLOCK_INIT;
	inline static std::unordered_map<const void *, std::vector<const void *>> sGraph;
	inline static std::unordered_map<const void *, std::string> sNames;
	inline static std::unordered_set<uint64_t> sReportedPairs;
	inline static std::string sLastCycle;
};

class DX12ScopedSrwSharedLock
{
public:
	DX12ScopedSrwSharedLock(SRWLOCK *lock, const char *name = nullptr) noexcept
		: mLock(lock)
	{
		if (mLock) {
			DX12LockOrderChecker::OnAcquire(mLock, name);
			AcquireSRWLockShared(mLock);
		}
	}

	~DX12ScopedSrwSharedLock() noexcept
	{
		if (mLock) {
			ReleaseSRWLockShared(mLock);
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
			AcquireSRWLockExclusive(mLock);
		}
	}

	~DX12ScopedSrwExclusiveLock() noexcept
	{
		if (mLock) {
			ReleaseSRWLockExclusive(mLock);
			DX12LockOrderChecker::OnRelease(mLock);
		}
	}

	DX12ScopedSrwExclusiveLock(const DX12ScopedSrwExclusiveLock &) = delete;
	DX12ScopedSrwExclusiveLock &operator=(const DX12ScopedSrwExclusiveLock &) = delete;

private:
	SRWLOCK *mLock = nullptr;
};

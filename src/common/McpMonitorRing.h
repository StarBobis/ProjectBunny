#pragma once

// Shared lock-free shared-memory monitor ring ABI and per-instance channel
// for ProjectBunny DX11 & DX12 MCP diagnostic monitors (zero header globals).

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace migoto::mcp {

inline constexpr std::uint32_t kMonitorMagic = 0x4d444250u;
inline constexpr std::uint32_t kMonitorVersion = 1u;
inline constexpr std::uint32_t kMonitorCapacity = 4096u;
inline constexpr std::size_t kMonitorMessageBytes = 512u;
inline constexpr std::uint64_t kMonitorObserverStaleMs = 2000u;
inline constexpr std::uint64_t kMonitorPresentHeartbeatMs = 1000u;

enum class MonitorEvent : std::uint32_t {
	Warning = 1,
	Info = 2,
	Debug = 3,
	Phase = 10,
	Present = 11,
	Attach = 12,
	Detach = 13,
	Failure = 14,
	Identity = 15,
	Module = 16,
};

struct alignas(8) MonitorRecord {
	volatile LONG busy;
	std::uint32_t kind;
	volatile LONG64 sequence;
	std::uint32_t pid;
	std::uint32_t tid;
	std::uint64_t tick;
	std::uint64_t processStart;
	std::uint32_t detail;
	std::uint32_t length;
	char message[kMonitorMessageBytes];
};

struct alignas(8) MonitorRegion {
	std::uint32_t magic;
	std::uint32_t version;
	std::uint32_t capacity;
	std::uint32_t recordSize;
	volatile LONG64 head;
	volatile LONG active;
	volatile LONG level;
	volatile LONG64 observerTick;
	MonitorRecord records[kMonitorCapacity];
};

static_assert(sizeof(MonitorRecord) == 560);
static_assert(offsetof(MonitorRecord, message) == 48);
static_assert(offsetof(MonitorRegion, records) == 40);
static_assert(kMonitorMagic == 0x4d444250u);
static_assert(kMonitorCapacity == 4096u);
static_assert(kMonitorMessageBytes == 512u);
static_assert(static_cast<std::uint32_t>(MonitorEvent::Module) == 16u);

inline bool FormatProcessBasenameUtf8(char *out, std::size_t outSize) noexcept
{
	if (!out || outSize == 0)
		return false;
	out[0] = '\0';
	wchar_t image[MAX_PATH]{};
	const DWORD length = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
	if (!length || length >= ARRAYSIZE(image))
		return false;
	const wchar_t *slash = std::wcsrchr(image, L'\\');
	const wchar_t *name = slash ? slash + 1 : image;
	return WideCharToMultiByte(CP_UTF8, 0, name, -1, out,
		static_cast<int>(outSize), nullptr, nullptr) > 0;
}

inline bool FormatModulePathUtf8(const void *addressInModule, char *out, std::size_t outSize) noexcept
{
	if (!addressInModule || !out || outSize == 0)
		return false;
	out[0] = '\0';
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(addressInModule), &module))
		return false;
	wchar_t path[MAX_PATH]{};
	const DWORD size = GetModuleFileNameW(module, path, ARRAYSIZE(path));
	if (!size || size >= ARRAYSIZE(path))
		return false;
	return WideCharToMultiByte(CP_UTF8, 0, path, -1, out,
		static_cast<int>(outSize), nullptr, nullptr) > 0;
}

class MonitorChannel
{
public:
	static bool IsRegionActive(MonitorRegion *region, std::uint64_t now) noexcept
	{
		if (!region || region->active != 1)
			return false;
		const LONG64 observed = InterlockedCompareExchange64(&region->observerTick, 0, 0);
		return observed > 0 &&
			now - static_cast<std::uint64_t>(observed) <= kMonitorObserverStaleMs;
	}

	bool IsAttached() const noexcept
	{
		return mRegion.load(std::memory_order_acquire) != nullptr;
	}

	bool IsActive(std::uint64_t now) const noexcept
	{
		return IsRegionActive(mRegion.load(std::memory_order_acquire), now);
	}

	bool TryAttach(const wchar_t *mappingName) noexcept
	{
		if (!mappingName || mRegion.load(std::memory_order_acquire) != nullptr)
			return false;
		if (mOpening.test_and_set(std::memory_order_acquire))
			return false;
		HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mappingName);
		auto *view = mapping
			? static_cast<MonitorRegion *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(MonitorRegion)))
			: nullptr;
		const bool accepted = view != nullptr &&
			view->magic == kMonitorMagic &&
			view->version == kMonitorVersion &&
			view->capacity == kMonitorCapacity &&
			view->recordSize == sizeof(MonitorRecord);
		if (accepted) {
			FILETIME created{}, exited{}, kernel{}, user{};
			if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
				mProcessStart = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) |
					created.dwLowDateTime;
			mMapping = mapping;
			mRegion.store(view, std::memory_order_release);
		} else {
			if (view)
				UnmapViewOfFile(view);
			if (mapping)
				CloseHandle(mapping);
		}
		mOpening.clear(std::memory_order_release);
		return accepted;
	}

	void Emit(MonitorEvent kind, const char *text, std::uint32_t detail = 0) noexcept
	{
		MonitorRegion *region = mRegion.load(std::memory_order_acquire);
		if (!region || region->active != 1)
			return;
		const std::uint64_t now = GetTickCount64();
		if (!IsRegionActive(region, now))
			return;
		const LONG64 sequence = InterlockedIncrement64(&region->head);
		MonitorRecord &record = region->records[(sequence - 1) % kMonitorCapacity];
		if (InterlockedCompareExchange(&record.busy, 1, 0) != 0)
			return;
		// A delayed producer must never overwrite a newer event in the same slot.
		if (record.sequence < sequence) {
			InterlockedExchange64(&record.sequence, 0);
			record.kind = static_cast<std::uint32_t>(kind);
			record.pid = GetCurrentProcessId();
			record.tid = GetCurrentThreadId();
			record.tick = now;
			record.processStart = mProcessStart;
			record.detail = detail;
			const char *safeText = text ? text : "";
			const std::size_t length = strnlen_s(safeText, kMonitorMessageBytes);
			if (length != 0)
				std::memcpy(record.message, safeText, length);
			record.length = static_cast<std::uint32_t>(length);
			InterlockedExchange64(&record.sequence, sequence);
		}
		InterlockedExchange(&record.busy, 0);
	}

	bool WantsLog(std::uint32_t level, bool firstFrame, std::uint32_t activeConfigLoads) const noexcept
	{
		MonitorRegion *region = mRegion.load(std::memory_order_acquire);
		if (!region || region->active != 1)
			return false;
		const LONG requested = region->level;
		// Retain startup/config-reload INFO logs even under the runtime warning filter.
		const bool loading = firstFrame || activeConfigLoads != 0;
		const bool accepted = requested >= static_cast<LONG>(level) ||
			(loading && level <= static_cast<std::uint32_t>(MonitorEvent::Info));
		return accepted && IsRegionActive(region, GetTickCount64());
	}

	void Detach(bool unmapAndClose, const char *detachMessage) noexcept
	{
		MonitorRegion *view = mRegion.load(std::memory_order_acquire);
		if (detachMessage)
			Emit(MonitorEvent::Detach, detachMessage);
		mRegion.store(nullptr, std::memory_order_release);
		if (unmapAndClose) {
			HANDLE mapping = mMapping;
			mMapping = nullptr;
			if (view)
				UnmapViewOfFile(view);
			if (mapping)
				CloseHandle(mapping);
		}
	}

private:
	std::atomic<MonitorRegion *> mRegion{nullptr};
	HANDLE mMapping = nullptr;
	std::atomic_flag mOpening = ATOMIC_FLAG_INIT;
	std::uint64_t mProcessStart = 0;
};

} // namespace migoto::mcp

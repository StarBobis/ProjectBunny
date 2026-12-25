#include "Runtime/DX12McpMonitor.h"

#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace DX12McpMonitor
{
namespace
{
constexpr wchar_t MappingName[] = L"Local\\ProjectBunny-DX12-Monitor-v1";
constexpr unsigned Capacity = 4096;
constexpr unsigned MessageBytes = 512;

struct alignas(8) Record
{
	volatile LONG busy;
	uint32_t kind;
	volatile LONG64 sequence;
	uint32_t pid, tid;
	uint64_t tick, processStart;
	uint32_t detail, length;
	char text[MessageBytes];
};

struct alignas(8) Region
{
	uint32_t magic, version, capacity, recordSize;
	volatile LONG64 head;
	volatile LONG active, level;
	volatile LONG64 observerTick;
	Record records[Capacity];
};

static_assert(sizeof(Record) == 560 && offsetof(Record, text) == 48);
static_assert(offsetof(Region, records) == 40);

std::atomic<Region *> channel{};
std::atomic_flag opening{};
std::atomic<bool> firstPresent{true};
std::atomic<unsigned> configLoads{0};
std::atomic<ULONGLONG> nextHeartbeat{};
HANDLE keepMapping = nullptr;
uint64_t processStart = 0;
char imageName[MessageBytes]{};

bool Active(const Region *region, ULONGLONG now)
{
	return region && region->active == 1 && region->observerTick > 0 &&
		now - static_cast<ULONGLONG>(region->observerTick) <= 2000;
}

void Identity(Kind kind)
{
	Emit(kind, imageName);
	if (kind != Kind::Attach)
		return;
	HMODULE module = nullptr;
	wchar_t path[MAX_PATH]{};
	char utf8[MessageBytes]{};
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&channel), &module)) {
		const DWORD size = GetModuleFileNameW(module, path, ARRAYSIZE(path));
		if (size && size < ARRAYSIZE(path) &&
			WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), nullptr, nullptr))
			Emit(Kind::Module, utf8);
	}
}
}

void Emit(Kind kind, const char *text, uint32_t detail) noexcept
{
	auto *region = channel.load(std::memory_order_acquire);
	const auto now = GetTickCount64();
	if (!Active(region, now))
		return;
	const auto sequence = InterlockedIncrement64(&region->head);
	auto &record = region->records[(sequence - 1) % Capacity];
	if (InterlockedCompareExchange(&record.busy, 1, 0) != 0)
		return;
	if (record.sequence < sequence) {
		InterlockedExchange64(&record.sequence, 0);
		record.kind = static_cast<unsigned>(kind);
		record.pid = GetCurrentProcessId();
		record.tid = GetCurrentThreadId();
		record.tick = now;
		record.processStart = processStart;
		record.detail = detail;
		record.length = static_cast<uint32_t>(strnlen_s(text, MessageBytes));
		memcpy(record.text, text, record.length);
		InterlockedExchange64(&record.sequence, sequence);
	}
	InterlockedExchange(&record.busy, 0);
}

void Attach() noexcept
{
	if (channel.load(std::memory_order_acquire) || opening.test_and_set(std::memory_order_acquire))
		return;
	HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, MappingName);
	auto *view = mapping ? static_cast<Region *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Region))) : nullptr;
	if (view && view->magic == 0x4d444250 && view->version == 1 &&
		view->capacity == Capacity && view->recordSize == sizeof(Record)) {
		FILETIME created{}, exit{}, kernel{}, user{};
		GetProcessTimes(GetCurrentProcess(), &created, &exit, &kernel, &user);
		processStart = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
		wchar_t image[MAX_PATH]{};
		const auto size = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
		if (size && size < ARRAYSIZE(image)) {
			const wchar_t *name = wcsrchr(image, L'\\');
			WideCharToMultiByte(CP_UTF8, 0, name ? name + 1 : image, -1, imageName,
				sizeof(imageName), nullptr, nullptr);
		}
		keepMapping = mapping;
		channel.store(view, std::memory_order_release);
		Identity(Kind::Attach);
	} else {
		if (view)
			UnmapViewOfFile(view);
		if (mapping)
			CloseHandle(mapping);
	}
	opening.clear(std::memory_order_release);
}

void Detach() noexcept
{
	Emit(Kind::Detach, "dll_detach");
	// The view is process-owned. Published readers can still be writing
	// during process termination, so leave the kernel to reclaim it.
	channel.store(nullptr, std::memory_order_release);
}

void Present(unsigned frame) noexcept
{
	const auto now = GetTickCount64();
	auto due = nextHeartbeat.load(std::memory_order_relaxed);
	if (now < due || !nextHeartbeat.compare_exchange_strong(due, now + 1000, std::memory_order_relaxed))
		return;
	Attach();
	if (firstPresent.exchange(false, std::memory_order_relaxed))
		Emit(Kind::Phase, "first_present");
	Identity(Kind::Identity);
	Emit(Kind::Present, "present", frame);
}

ConfigLoad::ConfigLoad() noexcept
{
	configLoads.fetch_add(1, std::memory_order_acq_rel);
}

ConfigLoad::~ConfigLoad() noexcept
{
	configLoads.fetch_sub(1, std::memory_order_acq_rel);
}

bool WantsLog(Kind level) noexcept
{
	const auto *region = channel.load(std::memory_order_acquire);
	if (!region || !Active(region, GetTickCount64()))
		return false;
	if (region->level >= static_cast<LONG>(level))
		return true;
	if (level == Kind::Info &&
		(firstPresent.load(std::memory_order_relaxed) ||
		 configLoads.load(std::memory_order_acquire) > 0))
		return true;
	return false;
}

bool WantsLog() noexcept
{
	return WantsLog(Kind::Warning);
}

bool WantsDebugLog() noexcept
{
	return WantsLog(Kind::Debug);
}

void Log(const char *function, const char *fields, Kind level) noexcept
{
	if (!WantsLog(level))
		return;
	const char *safeFunc = function ? function : "";
	const char *safeFields = fields ? fields : "";
	char line[MessageBytes]{};
	_snprintf_s(line, sizeof(line), _TRUNCATE, "%s%s%s", safeFunc, safeFields[0] ? " " : "", safeFields);
	Emit(level, line);
}

void Log(const char *function, const char *fields, bool important) noexcept
{
	Log(function, fields, important ? Kind::Info : Kind::Debug);
}
}

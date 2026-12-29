#include "Runtime/DX12McpMonitor.h"
#include "McpMonitorRing.h"

#include <Windows.h>
#include <atomic>
#include <cstdio>

namespace DX12McpMonitor
{
namespace
{
constexpr wchar_t MappingName[] = L"Local\\ProjectBunny-DX12-Monitor-v1";

migoto::mcp::MonitorChannel channel;
std::atomic<bool> firstPresent{true};
std::atomic<unsigned> configLoads{0};
std::atomic<ULONGLONG> nextHeartbeat{0};

void Identity(Kind kind) noexcept
{
	char utf8[migoto::mcp::kMonitorMessageBytes]{};
	migoto::mcp::FormatProcessBasenameUtf8(utf8, sizeof(utf8));
	Emit(kind, utf8);
	if (kind != Kind::Attach)
		return;
	char moduleUtf8[migoto::mcp::kMonitorMessageBytes]{};
	if (migoto::mcp::FormatModulePathUtf8(&channel, moduleUtf8, sizeof(moduleUtf8)))
		Emit(Kind::Module, moduleUtf8);
}
} // namespace

void Emit(Kind kind, const char *text, uint32_t detail) noexcept
{
	channel.Emit(static_cast<migoto::mcp::MonitorEvent>(kind), text, detail);
}

void Attach() noexcept
{
	if (!channel.TryAttach(MappingName))
		return;
	Identity(Kind::Attach);
}

void Detach() noexcept
{
	// The view is process-owned. Published readers can still be writing
	// during process termination, so leave the kernel to reclaim it.
	channel.Detach(false, "dll_detach");
}

void Present(unsigned frame) noexcept
{
	const auto now = GetTickCount64();
	auto due = nextHeartbeat.load(std::memory_order_relaxed);
	if (now < due || !nextHeartbeat.compare_exchange_strong(
			due, now + migoto::mcp::kMonitorPresentHeartbeatMs, std::memory_order_relaxed))
		return;
	Attach();
	if (firstPresent.exchange(false, std::memory_order_relaxed))
		Emit(Kind::Phase, "first_present");
	if (!channel.IsAttached())
		return;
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
	return channel.WantsLog(
		static_cast<uint32_t>(level),
		firstPresent.load(std::memory_order_relaxed),
		configLoads.load(std::memory_order_acquire));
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
	char line[migoto::mcp::kMonitorMessageBytes]{};
	_snprintf_s(line, sizeof(line), _TRUNCATE, "%s%s%s", safeFunc, safeFields[0] ? " " : "", safeFields);
	Emit(level, line);
}

void Log(const char *function, const char *fields, bool important) noexcept
{
	Log(function, fields, important ? Kind::Info : Kind::Debug);
}
}

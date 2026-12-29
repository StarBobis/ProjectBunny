#include "McpDiagnostics.h"
#include "McpMonitorRing.h"

#include <Windows.h>
#include <cstdio>
#include <cwchar>

namespace Dx11Diagnostics {
namespace {
constexpr wchar_t MappingName[] = L"Local\\ProjectBunny-DX11-Monitor-v1";
constexpr ULONGLONG PresentHeartbeatMs = migoto::mcp::kMonitorPresentHeartbeatMs;
constexpr ULONGLONG AttachRetryMs = 1000;
constexpr ULONGLONG IdentityRefreshMs = 3000;

migoto::mcp::MonitorChannel channel;
std::atomic<bool> first_frame{true};
std::atomic<unsigned> config_loads{0};
std::atomic<ULONGLONG> next_heartbeat{0};
std::atomic<ULONGLONG> next_identity{0};
std::atomic<ULONGLONG> next_attach{0};

migoto::mcp::MonitorEvent ToMonitorEvent(Event kind) noexcept
{
    return static_cast<migoto::mcp::MonitorEvent>(kind);
}

bool TryAttachChannel() noexcept
{
    if (!channel.TryAttach(MappingName))
        return false;
    attached.store(true, std::memory_order_release);
    return true;
}

void Identity(Event kind, uint32_t detail) noexcept
{
    char utf8[migoto::mcp::kMonitorMessageBytes]{};
    migoto::mcp::FormatProcessBasenameUtf8(utf8, sizeof(utf8));
    channel.Emit(ToMonitorEvent(kind), utf8, detail);
}
} // namespace

std::atomic<bool> attached{false};

void OnDllAttach() noexcept
{
    // The bridge creates the channel before launch. No worker, file I/O,
    // allocation or wait is needed under the loader lock.
    if (TryAttachChannel())
        Identity(Event::Attach, 0);
}

void OnDllDetach(bool terminating) noexcept
{
    channel.Emit(migoto::mcp::MonitorEvent::Detach, terminating ? "process_terminating" : "dll_unloaded");
    attached.store(false, std::memory_order_release);
    channel.Detach(true, nullptr);
}

void OnPresent(unsigned frame) noexcept
{
    const auto tick = GetTickCount64();
    if (auto retry = next_attach.load(std::memory_order_relaxed);
        !attached.load(std::memory_order_relaxed) && tick >= retry &&
        next_attach.compare_exchange_strong(retry, tick + AttachRetryMs, std::memory_order_relaxed)) {
        if (TryAttachChannel())
            Identity(Event::Attach, 1);
    }
    if (first_frame.load(std::memory_order_relaxed) && first_frame.exchange(false, std::memory_order_relaxed))
        Phase("first_present");
    if (!attached.load(std::memory_order_relaxed))
        return;
    if (auto due = next_heartbeat.load(std::memory_order_relaxed);
        tick >= due && next_heartbeat.compare_exchange_strong(due, tick + PresentHeartbeatMs, std::memory_order_relaxed)) {
        // A new observer may have missed the original attach in a full ring.
        if (auto identity_due = next_identity.load(std::memory_order_relaxed);
            tick >= identity_due && channel.IsActive(tick) &&
            next_identity.compare_exchange_strong(identity_due, tick + IdentityRefreshMs, std::memory_order_relaxed))
            Identity(Event::Identity, 0);
        channel.Emit(migoto::mcp::MonitorEvent::Present, "present", frame);
    }
}

void Phase(const char* message) noexcept
{
    channel.Emit(migoto::mcp::MonitorEvent::Phase, message);
}

void Failure(const char* message, uint32_t code) noexcept
{
    channel.Emit(migoto::mcp::MonitorEvent::Failure, message, code);
}

bool WantsLog(unsigned level) noexcept
{
    return channel.WantsLog(
        level,
        first_frame.load(std::memory_order_relaxed),
        config_loads.load(std::memory_order_relaxed));
}

void RecordLog(unsigned level, const char* format, va_list args) noexcept
{
    if (!WantsLog(level))
        return;
    char text[migoto::mcp::kMonitorMessageBytes]{};
    va_list copy;
    va_copy(copy, args);
    _vsnprintf_s(text, _countof(text), _TRUNCATE, format, copy);
    va_end(copy);
    channel.Emit(static_cast<migoto::mcp::MonitorEvent>(level), text);
}

void RecordLog(unsigned level, const wchar_t* format, va_list args) noexcept
{
    if (!WantsLog(level))
        return;
    wchar_t wide[migoto::mcp::kMonitorMessageBytes / 4]{};
    char text[migoto::mcp::kMonitorMessageBytes]{};
    va_list copy;
    va_copy(copy, args);
    _vsnwprintf_s(wide, _countof(wide), _TRUNCATE, format, copy);
    va_end(copy);
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, _countof(text), nullptr, nullptr);
    channel.Emit(static_cast<migoto::mcp::MonitorEvent>(level), text);
}

ConfigLoad::ConfigLoad() noexcept
{
    config_loads.fetch_add(1, std::memory_order_relaxed);
    Phase("loading_config");
}

ConfigLoad::~ConfigLoad() noexcept
{
    Phase("config_load_finished");
    config_loads.fetch_sub(1, std::memory_order_relaxed);
}
}

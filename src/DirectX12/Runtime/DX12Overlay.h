// In-game overlay status state: stacked transient notice queue rendered inside
// the game window by DX12NativeOverlay. Split from DX12Runtime.h; keep
// declarations in the layer that owns them.
#pragma once

#include "DX12VmFrameVariablesUtils.h"
#include "DirectX11/SSMTOverlayText.h"

#include <array>
#include <atomic>
#include <deque>
#include <string>
#include <vector>

enum class DX12OverlayNoticeSeverity : int
{
	Dire = 0,             // 20s, Red
	Warning = 1,          // 10s, OrangeRed
	WarningMonospace = 2, // 10s, OrangeRed (monospace)
	Notice = 3,           //  5s, Orange
	Info = 4,             //  2s, LimeGreen
};

struct DX12OverlayNotice
{
	DX12OverlayNoticeSeverity severity = DX12OverlayNoticeSeverity::Info;
	std::wstring text;
	COLORREF color = RGB(50, 205, 50);
	DWORD durationMs = 2000;
	// 0 until first Present observes the notice, so early startup warnings
	// stay visible for their full duration after the swap chain begins presenting.
	ULONGLONG expireTick = 0;
	bool monospace = false;
};

class DX12OverlayStatusState
{
public:
	static constexpr size_t kMaxNotices = 10;
	static constexpr size_t kMaxQueuedPerLevel = 256;
	static constexpr size_t kSeverityLevels = 5;

	SRWLOCK lock;
	std::array<std::deque<DX12OverlayNotice>, kSeverityLevels> queues;
	// Latched by SetStatusOnce: the one notice that must not come back.
	bool announced = false;
	// Per-frame dedup guard for ClearNoticesOncePerFrame (DX11 Overlay::ClearNotices parity).
	LONG lastClearedFrame = -1;

	DX12OverlayStatusState()
	{
		InitializeSRWLock(&lock);
	}

	static DX12OverlayStatusState &Get()
	{
		static DX12OverlayStatusState state;
		return state;
	}

	inline static std::atomic<bool> sShowWarnings{ true };
	inline static std::atomic<size_t> sNoticeCount{ 0 };

	static size_t SeverityIndex(DX12OverlayNoticeSeverity severity) noexcept
	{
		const int raw = static_cast<int>(severity);
		return (raw >= 0 && raw < static_cast<int>(kSeverityLevels)) ? static_cast<size_t>(raw) : (kSeverityLevels - 1);
	}

	static size_t TotalQueuedLocked(const DX12OverlayStatusState &state) noexcept
	{
		size_t total = 0;
		for (const auto &q : state.queues)
			total += q.size();
		return total;
	}

	static void SetShowWarnings(bool enabled)
	{
		sShowWarnings.store(enabled, std::memory_order_relaxed);
	}

	static bool ShowWarningsEnabled()
	{
		return sShowWarnings.load(std::memory_order_relaxed);
	}

	static bool IsWarningSeverity(DX12OverlayNoticeSeverity severity) noexcept
	{
		return severity != DX12OverlayNoticeSeverity::Info;
	}

	static COLORREF DefaultColorForSeverity(DX12OverlayNoticeSeverity severity) noexcept
	{
		switch (severity) {
		case DX12OverlayNoticeSeverity::Dire:             return RGB(255, 64, 64);
		case DX12OverlayNoticeSeverity::Warning:          return RGB(255, 100, 32);
		case DX12OverlayNoticeSeverity::WarningMonospace: return RGB(255, 100, 32);
		case DX12OverlayNoticeSeverity::Notice:           return RGB(255, 165, 0);
		case DX12OverlayNoticeSeverity::Info:
		default:                                          return RGB(50, 205, 50);
		}
	}

	static DWORD DefaultDurationForSeverity(DX12OverlayNoticeSeverity severity) noexcept
	{
		switch (severity) {
		case DX12OverlayNoticeSeverity::Dire:             return 20000;
		case DX12OverlayNoticeSeverity::Warning:          return 10000;
		case DX12OverlayNoticeSeverity::WarningMonospace: return 10000;
		case DX12OverlayNoticeSeverity::Notice:           return 5000;
		case DX12OverlayNoticeSeverity::Info:
		default:                                          return 2000;
		}
	}

	static std::wstring LocalizeNoticeForDisplay(const wchar_t *english)
	{
		if (!english || !english[0])
			return {};
		if (!SSMTOverlayText::UseChinese())
			return english;
		const std::wstring_view sv(english);
		if (sv == L"MODS: ON")
			return L"Mod 已开启";
		if (sv == L"MODS: OFF")
			return L"Mod 已关闭";
		if (sv == L"Forced fullscreen enabled (next mode switch)")
			return L"已启用强制全屏（下次模式切换生效）";
		if (sv == L"Forced fullscreen disabled")
			return L"已关闭强制全屏";
		if (sv == L"force_full_screen_on_key failed: no active swap chain")
			return L"force_full_screen_on_key：找不到活动交换链";
		if (sv == L"Enable Hunting before Frame Dump")
			return L"请先开启 Hunting 模式再进行帧分析";
		if (sv == L"Frame analysis aborted")
			return L"帧分析已中止";
		if (sv.starts_with(L"Frame analysis saved to "))
			return L"帧分析已保存到 " + std::wstring(sv.substr(24));
		if (sv.starts_with(L"Reloaded config"))
			return L"配置已重载" + std::wstring(sv.substr(15));
		if (sv.starts_with(L"Copied "))
			return L"已复制 " + std::wstring(sv.substr(7));
		if (sv.starts_with(L"Marked "))
			return L"已标记 " + std::wstring(sv.substr(7));
		if (sv.starts_with(L"> successfully reloaded shaders from ShaderFixes"))
			return L"> 已从 ShaderFixes 重载着色器";
		if (sv.starts_with(L"> FAILED to reload shaders from ShaderFixes"))
			return L"> 从 ShaderFixes 重载着色器失败";
		if (sv.starts_with(L"WARNING: Unknown option: "))
			return L"警告：未知选项：" + std::wstring(sv.substr(25));
		return std::wstring(english);
	}

	static void PostNoticeLocked(
		DX12OverlayNoticeSeverity severity, const wchar_t *status,
		COLORREF color, DWORD durationMs)
	{
		if (!status || !status[0])
			return;
		DX12OverlayStatusState &state = Get();
		auto &q = state.queues[SeverityIndex(severity)];
		// Coalesce identical consecutive messages rather than filling all slots.
		if (!q.empty() &&
			q.back().severity == severity &&
			q.back().text == status) {
			q.back().color = color;
			q.back().durationMs = durationMs ? durationMs : DefaultDurationForSeverity(severity);
			q.back().expireTick = 0;
			return;
		}
		DX12OverlayNotice entry;
		entry.severity = severity;
		entry.text = status;
		entry.color = color;
		entry.durationMs = durationMs ? durationMs : DefaultDurationForSeverity(severity);
		entry.expireTick = 0;
		entry.monospace = (severity == DX12OverlayNoticeSeverity::WarningMonospace);
		while (q.size() >= kMaxNotices)
			q.pop_front();
		q.push_back(std::move(entry));
		sNoticeCount.store(TotalQueuedLocked(state), std::memory_order_release);
	}

	static const char *SeverityLogName(DX12OverlayNoticeSeverity severity) noexcept
	{
		switch (severity) {
		case DX12OverlayNoticeSeverity::Dire:             return "dire";
		case DX12OverlayNoticeSeverity::Warning:          return "warning";
		case DX12OverlayNoticeSeverity::WarningMonospace: return "warning_monospace";
		case DX12OverlayNoticeSeverity::Notice:           return "notice";
		case DX12OverlayNoticeSeverity::Info:
		default:                                          return "info";
		}
	}

	static void MirrorNoticeToLog(DX12OverlayNoticeSeverity severity, const wchar_t *status)
	{
		if (!status || !status[0])
			return;
		const migoto::LogVerbosity level = IsWarningSeverity(severity)
			? migoto::LogVerbosity::WARNING
			: migoto::LogVerbosity::INFO;
		if (!DX12DiagLog::CanEmit(level))
			return;
		const int srcLen = static_cast<int>(wcslen(status));
		const int utf8Bytes = WideCharToMultiByte(CP_UTF8, 0, status, srcLen, nullptr, 0, nullptr, nullptr);
		if (utf8Bytes <= 0)
			return;
		std::string utf8(static_cast<size_t>(utf8Bytes), '\0');
		const int written = WideCharToMultiByte(CP_UTF8, 0, status, srcLen, utf8.data(), utf8Bytes, nullptr, nullptr);
		if (written <= 0)
			return;
		utf8.resize(static_cast<size_t>(written));
		std::string escaped;
		escaped.reserve(utf8.size() + 8);
		for (char ch : utf8) {
			const unsigned char uc = static_cast<unsigned char>(ch);
			if (ch == '"' || ch == '\\') {
				escaped.push_back('\\');
				escaped.push_back(ch);
			} else if (ch == '\r' || ch == '\n' || ch == '\t') {
				escaped.push_back(' ');
			} else if (uc >= 32) {
				escaped.push_back(ch);
			}
		}
		DX12DiagLog::Fields("DX12OverlayNotice",
			"\"severity\":\"%s\",\"message\":\"%s\"",
			SeverityLogName(severity), escaped.c_str());
	}

	static void PostNotice(
		DX12OverlayNoticeSeverity severity, const wchar_t *status, DWORD durationOverrideMs = 0)
	{
		if (!status || !status[0])
			return;
		// Mirror to d3d12_log.txt even when show_warnings = 0 (DX11 LogOverlayW parity).
		MirrorNoticeToLog(severity, status);
		if (IsWarningSeverity(severity) && !sShowWarnings.load(std::memory_order_relaxed))
			return;
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PostNoticeLocked(
			severity, status,
			DefaultColorForSeverity(severity),
			durationOverrideMs ? durationOverrideMs : DefaultDurationForSeverity(severity));
		ReleaseSRWLockExclusive(&state.lock);
	}

	static void SetStatus(const wchar_t *status)
	{
		if (!status || !status[0])
			return;
		MirrorNoticeToLog(DX12OverlayNoticeSeverity::Info, status);
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), 4000);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static void SetStatusOnce(const wchar_t *status)
	{
		if (!status || !status[0])
			return;
		bool posted = false;
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		if (!state.announced) {
			state.announced = true;
			posted = true;
			PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), 4000);
		}
		ReleaseSRWLockExclusive(&state.lock);
		if (posted)
			MirrorNoticeToLog(DX12OverlayNoticeSeverity::Info, status);
	}

	static void SetWarning(const wchar_t *status)
	{
		PostNotice(DX12OverlayNoticeSeverity::Warning, status);
	}

	static void SetError(const wchar_t *status)
	{
		PostNotice(DX12OverlayNoticeSeverity::Dire, status);
	}

	static void SetTemporary(const wchar_t *status, DWORD durationMs)
	{
		if (!status || !status[0])
			return;
		MirrorNoticeToLog(DX12OverlayNoticeSeverity::Info, status);
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), durationMs);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static void ClearNotices()
	{
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		for (auto &q : state.queues)
			q.clear();
		state.lastClearedFrame = -1;
		sNoticeCount.store(0, std::memory_order_release);
		ReleaseSRWLockExclusive(&state.lock);
	}

	// DX11 Overlay::ClearNotices parity: clears queued notices at most once per
	// rendered frame so multiple reload/mark actions on the same frame do not
	// wipe each other's diagnostics.
	static void ClearNoticesOncePerFrame()
	{
		const LONG frame = DX12RuntimeState::GetPresentCount();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		if (frame > 0 && state.lastClearedFrame == frame) {
			ReleaseSRWLockExclusive(&state.lock);
			return;
		}
		for (auto &q : state.queues)
			q.clear();
		if (frame > 0)
			state.lastClearedFrame = frame;
		sNoticeCount.store(0, std::memory_order_release);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static std::vector<std::wstring> GetOverlayNoticeMessages(DX12OverlayNoticeSeverity severity)
	{
		std::vector<std::wstring> out;
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockShared(&state.lock);
		const auto &q = state.queues[SeverityIndex(severity)];
		out.reserve(q.size());
		for (const auto &entry : q)
			out.push_back(entry.text);
		ReleaseSRWLockShared(&state.lock);
		return out;
	}

	static bool HasActiveNotices(ULONGLONG nowTick = 0)
	{
		if (sNoticeCount.load(std::memory_order_acquire) == 0)
			return false;
		const ULONGLONG now = nowTick ? nowTick : GetTickCount64();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PruneExpiredLocked(state, now, false);
		const bool hasAny = TotalQueuedLocked(state) > 0;
		ReleaseSRWLockExclusive(&state.lock);
		return hasAny;
	}

	// Collects up to kMaxNotices active notices prioritized by severity
	// (Dire > Warning > WarningMonospace > Notice > Info) so Info never evicts
	// higher-severity warnings, starting expiration timers on displayed notices.
	static bool CollectActiveNotices(std::vector<DX12OverlayNotice> &out, ULONGLONG nowTick = 0)
	{
		out.clear();
		if (sNoticeCount.load(std::memory_order_acquire) == 0)
			return false;
		const ULONGLONG now = nowTick ? nowTick : GetTickCount64();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PruneExpiredLocked(state, now, false);
		out.reserve(kMaxNotices);
		for (auto &q : state.queues) {
			for (DX12OverlayNotice &entry : q) {
				if (out.size() >= kMaxNotices)
					break;
				if (entry.expireTick == 0)
					entry.expireTick = now + (entry.durationMs ? entry.durationMs : 2000ull);
				out.push_back(entry);
			}
			if (out.size() >= kMaxNotices)
				break;
		}
		ReleaseSRWLockExclusive(&state.lock);
		return !out.empty();
	}

	// Backward-compatible single-notice accessor: returns the newest live notice
	// from the highest active severity level.
	static bool GetTransientStatus(wchar_t *status, size_t statusCount, COLORREF *color)
	{
		if (!status || statusCount == 0)
			return false;
		if (sNoticeCount.load(std::memory_order_acquire) == 0)
			return false;
		const ULONGLONG now = GetTickCount64();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PruneExpiredLocked(state, now, true);
		bool alive = false;
		for (auto &q : state.queues) {
			if (!q.empty()) {
				const DX12OverlayNotice &latest = q.back();
				wcsncpy_s(status, statusCount, latest.text.c_str(), _TRUNCATE);
				if (color)
					*color = latest.color;
				alive = true;
				break;
			}
		}
		ReleaseSRWLockExclusive(&state.lock);
		return alive;
	}

private:
	static void PruneExpiredLocked(DX12OverlayStatusState &state, ULONGLONG now, bool startTimers)
	{
		size_t remaining = 0;
		for (auto &q : state.queues) {
			auto it = q.begin();
			while (it != q.end()) {
				if (it->expireTick == 0) {
					if (startTimers)
						it->expireTick = now + (it->durationMs ? it->durationMs : 2000ull);
					++it;
				} else if (now >= it->expireTick) {
					it = q.erase(it);
				} else {
					++it;
				}
			}
			remaining += q.size();
		}
		sNoticeCount.store(remaining, std::memory_order_release);
	}
};

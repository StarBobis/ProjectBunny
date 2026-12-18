// In-game overlay status state: stacked transient notice queue rendered inside
// the game window by DX12NativeOverlay. Split from DX12Runtime.h; keep
// declarations in the layer that owns them.
#pragma once

#include "DX12VmFrameVariablesUtils.h"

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

	SRWLOCK lock;
	std::deque<DX12OverlayNotice> notices;
	// Latched by SetStatusOnce: the one notice that must not come back.
	bool announced = false;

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

	static void PostNoticeLocked(
		DX12OverlayNoticeSeverity severity, const wchar_t *status,
		COLORREF color, DWORD durationMs)
	{
		if (!status || !status[0])
			return;
		DX12OverlayStatusState &state = Get();
		// Coalesce identical consecutive messages rather than filling all 10 slots.
		if (!state.notices.empty() &&
			state.notices.back().severity == severity &&
			state.notices.back().text == status) {
			state.notices.back().color = color;
			state.notices.back().durationMs = durationMs ? durationMs : DefaultDurationForSeverity(severity);
			state.notices.back().expireTick = 0;
			return;
		}
		DX12OverlayNotice entry;
		entry.severity = severity;
		entry.text = status;
		entry.color = color;
		entry.durationMs = durationMs ? durationMs : DefaultDurationForSeverity(severity);
		entry.expireTick = 0;
		entry.monospace = (severity == DX12OverlayNoticeSeverity::WarningMonospace);
		while (state.notices.size() >= kMaxNotices)
			state.notices.pop_front();
		state.notices.push_back(std::move(entry));
		sNoticeCount.store(state.notices.size(), std::memory_order_release);
	}

	static void PostNotice(
		DX12OverlayNoticeSeverity severity, const wchar_t *status, DWORD durationOverrideMs = 0)
	{
		if (!status || !status[0])
			return;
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
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), 4000);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static void SetStatusOnce(const wchar_t *status)
	{
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		if (!state.announced) {
			state.announced = true;
			PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), 4000);
		}
		ReleaseSRWLockExclusive(&state.lock);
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
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PostNoticeLocked(DX12OverlayNoticeSeverity::Info, status, RGB(0, 255, 0), durationMs);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static void ClearNotices()
	{
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		state.notices.clear();
		sNoticeCount.store(0, std::memory_order_release);
		ReleaseSRWLockExclusive(&state.lock);
	}

	static bool HasActiveNotices(ULONGLONG nowTick = 0)
	{
		if (sNoticeCount.load(std::memory_order_acquire) == 0)
			return false;
		const ULONGLONG now = nowTick ? nowTick : GetTickCount64();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PruneExpiredLocked(state, now, false);
		const bool hasAny = !state.notices.empty();
		ReleaseSRWLockExclusive(&state.lock);
		return hasAny;
	}

	// Collects active notices for rendering and starts expiration timers on
	// notices being presented for the first time.
	static bool CollectActiveNotices(std::vector<DX12OverlayNotice> &out, ULONGLONG nowTick = 0)
	{
		out.clear();
		if (sNoticeCount.load(std::memory_order_acquire) == 0)
			return false;
		const ULONGLONG now = nowTick ? nowTick : GetTickCount64();
		DX12OverlayStatusState &state = Get();
		AcquireSRWLockExclusive(&state.lock);
		PruneExpiredLocked(state, now, true);
		out.reserve(state.notices.size());
		for (const DX12OverlayNotice &entry : state.notices)
			out.push_back(entry);
		ReleaseSRWLockExclusive(&state.lock);
		return !out.empty();
	}

	// Backward-compatible single-notice accessor: returns the newest live notice.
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
		const bool alive = !state.notices.empty();
		if (alive) {
			const DX12OverlayNotice &latest = state.notices.back();
			wcsncpy_s(status, statusCount, latest.text.c_str(), _TRUNCATE);
			if (color)
				*color = latest.color;
		}
		ReleaseSRWLockExclusive(&state.lock);
		return alive;
	}

private:
	static void PruneExpiredLocked(DX12OverlayStatusState &state, ULONGLONG now, bool startTimers)
	{
		auto it = state.notices.begin();
		while (it != state.notices.end()) {
			if (it->expireTick == 0) {
				if (startTimers)
					it->expireTick = now + (it->durationMs ? it->durationMs : 2000ull);
				++it;
			} else if (now >= it->expireTick) {
				it = state.notices.erase(it);
			} else {
				++it;
			}
		}
		sNoticeCount.store(state.notices.size(), std::memory_order_release);
	}
};

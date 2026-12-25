#pragma once

// ============================================================================
// DX12ProfilingHud - the bridge between the profiler's aggregation pass and
// the on-screen text overlay, plus the mode/freeze/config state both sides
// read.
//
// The profiler records into per-thread bucket tables while the game runs and
// the writer thread drains, merges and *formats* them once per interval. None
// of that may happen on the render thread, so the finished report is published
// here as one immutable text block and the render thread only ever copies it
// out.
//
// Render-thread cost:
//   - report unchanged (the common case, ~59 frames in 60): one acquire load
//     and a compare. No lock, no allocation, no formatting.
//   - report changed: a shared SRW acquisition and one memcpy of at most
//     kTextBytes. The writer publishes at most once per interval, so the lock
//     is never contended and the worst case is bounded - which is why a plain
//     lock beats a seqlock here, whose retry loop would put an unbounded worst
//     case on the render thread.
//
// This header deliberately depends on nothing but Windows and <atomic> so the
// profiler header can include it without a cycle: the mode it stores *is* the
// sampling gate (see DX12DiagProf::Enabled), and the pump-thread start that a
// mode change implies is done by DX12ProfilingCycleMode in
// Core/Diag/DX12Diag.h, which has both halves in scope.
// ============================================================================

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <stddef.h>
#include <string>
#include <string_view>
#include <string.h>
#include <unordered_map>
#include <vector>

struct DX12ProfilingCommandEntry
{
	std::string label;
	LONG64 calls = 0;
	LONG64 totalUs = 0;
	LONG64 exclusiveUs = 0;
	LONG64 maxUs = 0;
	LONG64 preCalls = 0;
	LONG64 preTotalUs = 0;
	LONG64 postCalls = 0;
	LONG64 postTotalUs = 0;
	bool post = false;
};

struct DX12ProfilingModSummary
{
	LONG64 shaderOverrideRuns = 0;
	LONG64 textureOverrideRuns = 0;
	LONG64 customShaderRuns = 0;
	LONG64 commandListRuns = 0;
	LONG64 resourceCopyRuns = 0;
	LONG64 implicitPostCtoCount = 0;
};

// ============================================================================
// Build stamp.
//
// __DATE__ is "Mmm dd yyyy" (the day is space padded) and __TIME__ is
// "hh:mm:ss"; the HUD prints "yyyy-mm-dd hh:mm:ss". It is compiled per
// translation unit, so it identifies the DLL a screenshot came from rather
// than the moment the game started - which is the only thing that makes a
// screenshot actionable ("is this the build with the fix?").
// ============================================================================
struct DX12BuildStamp
{
	static constexpr int kTextBytes = 20; // "2026-09-12 08:47:22" + NUL
	static constexpr const char *kMonths[12] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
	};

	char text[kTextBytes] = {};

	constexpr DX12BuildStamp()
	{
		const int day = (__DATE__[4] == ' ' ? 0 : __DATE__[4] - '0') * 10 +
			(__DATE__[5] - '0');
		int month = 1;
		for (int i = 0; i < 12; ++i) {
			if (__DATE__[0] == kMonths[i][0] &&
				__DATE__[1] == kMonths[i][1] &&
				__DATE__[2] == kMonths[i][2]) {
				month = i + 1;
				break;
			}
		}
		const int year = Digit(__DATE__[7]) * 1000 + Digit(__DATE__[8]) * 100 +
			Digit(__DATE__[9]) * 10 + Digit(__DATE__[10]);
		Put(0, year, 4);
		text[4] = '-';
		Put(5, month, 2);
		text[7] = '-';
		Put(8, day, 2);
		text[10] = ' ';
		Put(11, Digit(__TIME__[0]) * 10 + Digit(__TIME__[1]), 2);
		text[13] = ':';
		Put(14, Digit(__TIME__[3]) * 10 + Digit(__TIME__[4]), 2);
		text[16] = ':';
		Put(17, Digit(__TIME__[6]) * 10 + Digit(__TIME__[7]), 2);
		text[19] = '\0';
	}

	static constexpr int Digit(char c)
	{
		return c >= '0' && c <= '9' ? c - '0' : 0;
	}

	constexpr void Put(int at, int value, int digits)
	{
		for (int i = digits - 1; i >= 0; --i) {
			text[at + i] = static_cast<char>('0' + value % 10);
			value /= 10;
		}
	}
};

inline constexpr DX12BuildStamp kDX12BuildStamp = {};

// ============================================================================
// HUD LAYOUT - every knob of the on-screen report lives here.
//
// Tune these and nothing else:
//   kHudFontScale  - the one font knob. The glyph atlas is rasterized once at
//                    16px (DX12NativeOverlay's BuildFontAtlas) and the HUD
//                    draws its quads at this fraction of a cell, so 0.80 means
//                    ~12.8px tall text with 6.4px wide cells. Lower it for more
//                    rows per screen (each 0.05 is worth ~4 rows at 1080p);
//                    raise it towards 1.0 if the downscaled text looks too
//                    soft, and lower the atlas height instead if you want both
//                    crisp text and many rows.
//   kHudRowGapPx   - extra blank pixels between rows, on top of the cell.
//   kColumnX       - left edge of each column as a fraction of the usable
//                    width, so the layout is resolution independent: 1080p and
//                    1440p differ only in how many characters fit per column.
//   kTopN          - rows in the right column's spike table.
//
// The row and column budgets are not guessed here: the render thread measures
// the screen it draws on and publishes them (DX12ProfilingBudget), so one report
// fits a 1280x720 window and a 1440p panel instead of overlapping one of them.
// The constants in this struct are the ceilings those budgets are clamped to -
// raising kHudFontScale lowers the measured row count automatically.
// ============================================================================
struct DX12ProfilingLayout
{
	static constexpr float kHudFontScale = 0.72f;
	static constexpr float kHudRowGapPx = 1.4f;
	// The atlas cell in BuildFontAtlas, plus a pixel of external leading: the
	// budget below assumes the taller of the two GDI metrics so it can only
	// under-count the rows a screen holds, never over-count them.
	static constexpr float kBaseCellHeightPx = 17.0f;
	// Row pitch on screen. How many rows a screen holds is measured by the
	// render thread and published as the budget below; this constant only fixes
	// the pitch that budget is expressed in.
	static constexpr float kHudRowHeightPx =
		kBaseCellHeightPx * kHudFontScale + kHudRowGapPx;

	static constexpr int kColumnCount = 3;
	// Where each column starts. The width it may use is not derived from these
	// fractions: the writer gets it from the measured budget and the renderer
	// clips at the next column's start, so a long row can no longer run into
	// the column beside it at any resolution.
	static constexpr float kColumnX[kColumnCount] = { 0.0f, 0.34f, 0.67f };

	static constexpr int kTopN = 12;
	// Full-width lines above the three columns: identity, the two totals, the
	// frame cross-check, and the two legend lines. kTimeTableMaxRows is
	// derived from this, so the report's total row count does not change when
	// a line is added here - the left (elastic) table just gets one row less.
	static constexpr int kTitleLines = 5;
	static constexpr int kPreSkinFailureRows = 6;

	// Staging ceiling for one column line. The *budget* a report is formatted
	// against is measured per screen (see DX12ProfilingBudget); this only has to
	// cover the widest budget any screen can ask for, which is a 2560px panel
	// (0.33 * 2544px / 6.4px = 131 characters).
	static constexpr int kMaxColumnChars = 150;
	// Whole-report character ceiling. The overlay's glyph ring holds one quad
	// per character and the hunting text draws from the same ring, so a report
	// that grew past this would lose its tail silently. The row budget is
	// derived from it as well, which is what turns the ceiling into "fewer rows"
	// instead of "a truncated screen": 14000 characters is 45 rows of three
	// ~66-character columns on a 1280x720 window - the whole screen - and 43 of
	// the 70 rows a 1080p panel could hold. The overlay's ring is 15360 glyphs
	// (16-bit indices stop at 16384), which is what caps this.
	static constexpr size_t kMaxReportChars = 14000;

	// Fixed-array ceilings. The overlay indexes rows into a fixed array and the
	// writer stages columns in fixed arrays, so both need an upper bound; the
	// rows a screen actually gets come from the measured budget. 96 rows covers
	// a 1440p panel at the default font ((1440 - 24) / 15 = 94).
	static constexpr int kMaxReportLines = 96;
	// Used until the render thread publishes its first measurement: a 1080p
	// budget, so the very first window is sane rather than empty.
	static constexpr int kDefaultReportRows = 44;
	static constexpr int kDefaultLineChars = 190;
	static constexpr int kDefaultColumnChars[kColumnCount] = { 68, 62, 66 };

	// Column tag. A report line is one screen row; each of its up to three
	// column segments is introduced by (kColumnMark + index). The report is
	// plain ASCII otherwise (the glyph atlas covers 32..126 only), so a control
	// byte can never collide with a glyph and a segment can be placed without
	// parsing the words in it. A row with no marker at all is a full-width
	// title line.
	static constexpr unsigned char kColumnMark = 1;
};

// ============================================================================
// What the screen can hold: measured by the render thread, consumed by the
// writer thread.
//
// Every value is a count of rows or characters, because that is the unit both
// sides already work in - the render thread derives them from the back-buffer
// size and the font metrics it draws with, the writer formats its rows to fit
// them. Publishing them is what stopped the report from being laid out for a
// guessed screen: a 1280x720 window was formatted with 1920x1080 column widths,
// so every column ran into the one beside it, and with 1080p's row count, so a
// third of the report was emitted below the bottom of the screen.
// ============================================================================
struct DX12ProfilingBudget
{
	int rows = DX12ProfilingLayout::kDefaultReportRows;
	int lineChars = DX12ProfilingLayout::kDefaultLineChars;
	int columnChars[DX12ProfilingLayout::kColumnCount] = {
		DX12ProfilingLayout::kDefaultColumnChars[0],
		DX12ProfilingLayout::kDefaultColumnChars[1],
		DX12ProfilingLayout::kDefaultColumnChars[2],
	};
};

class DX12ProfilingHud
{
public:
	// Three pages, one per question a screenshot has to answer: where the frame
	// went (Overview, the three-column page), which buckets are actually burning
	// the time (Buckets, every row ranked, with /frame on each), and what the
	// counters and the per-frame one-shot costs say (Counters). Every page
	// states its own number in its header, so a screenshot is self-describing.
	enum class Mode : LONG
	{
		Off = 0,
		Overview,
		Buckets,
		Counters,
		TopCommandLists,
		TopCommands,
		CtoWarning,

		ModeCount,
	};

	static constexpr int kPageCount = static_cast<int>(Mode::ModeCount) - 1;

	static constexpr size_t kTextBytes = 16 * 1024;

	// --- aggregation window --------------------------------------------------
	// One report covers exactly this many presented frames. Counting frames
	// instead of milliseconds is what makes a report comparable with the one
	// before it and with a log line from another session: a wall-clock window
	// held 15 frames at 30fps and 72 at 144fps, and the maximum of a 6-frame
	// sample is a different statistic from the maximum of a 72-frame one, so
	// every `max` (and every window total) moved with the frame rate rather
	// than with the code being measured. At 500ms the HUD's own `max` columns
	// were the noisiest thing on screen - the exact opposite of what they are
	// for.
	//
	// The fallback below only exists so a session that renders at a few fps
	// still refreshes: a window is reported once it has this many frames, or -
	// if that takes longer than kWindowFrames frames at kWindowFallbackFps -
	// once it has at least kWindowMinFrames frames. That floor is what keeps
	// the fallback from degenerating back into the 15-frame window it replaced.
	static constexpr LONG kWindowFrames = 60;
	static constexpr LONG kWindowMinFrames = kWindowFrames / 2;
	static constexpr LONG kWindowFallbackFps = 20;

	// Longest a window may last before it is reported regardless of its frame
	// count: the target frame count at kWindowFallbackFps (3s for 60 frames),
	// or the explicitly configured [Hunting] monitor_performance_interval.
	static LONG64 WindowFallbackUs()
	{
		const LONG64 configured = sRefreshIntervalUs.load(std::memory_order_relaxed);
		if (configured > 0)
			return configured;
		return static_cast<LONG64>(kWindowFrames) * 1000000 /
			kWindowFallbackFps;
	}

	static void SetRefreshIntervalSeconds(float seconds)
	{
		if (!(seconds > 0.0f)) {
			sRefreshIntervalUs.store(0, std::memory_order_relaxed);
			return;
		}
		if (seconds < 0.1f)
			seconds = 0.1f;
		else if (seconds > 60.0f)
			seconds = 60.0f;
		sRefreshIntervalUs.store(static_cast<LONG64>(seconds * 1000000.0f), std::memory_order_relaxed);
	}

	static LONG64 ConfiguredRefreshIntervalUs()
	{
		return sRefreshIntervalUs.load(std::memory_order_relaxed);
	}

	// --- state ---------------------------------------------------------------
	static Mode GetMode()
	{
		return static_cast<Mode>(sMode.load(std::memory_order_relaxed));
	}

	static bool IsEnabled()
	{
		return sMode.load(std::memory_order_relaxed) !=
			static_cast<LONG>(Mode::Off);
	}

	static bool IsCommandProfilingActive()
	{
		const LONG m = sMode.load(std::memory_order_relaxed);
		return m == static_cast<LONG>(Mode::TopCommandLists) ||
			m == static_cast<LONG>(Mode::TopCommands);
	}

	static void SetMode(Mode mode)
	{
		const LONG raw = static_cast<LONG>(mode);
		if (raw >= 0 && raw < static_cast<LONG>(Mode::ModeCount))
			sMode.store(raw, std::memory_order_relaxed);
	}

	static bool IsFrozen()
	{
		return sFrozen.load(std::memory_order_relaxed) != 0;
	}

	// --- measured screen budget ----------------------------------------------
	// Read by the writer thread once per report, published by the render thread
	// only when its own measurement changed. Relaxed on both sides on purpose: a
	// reader that catches a half-updated budget formats one window to a blend of
	// the old and the new screen and the next window is right again, which is
	// cheaper than making the writer take a lock - or the render thread compare
	// five atomics per present - to make a display value atomic.
	static DX12ProfilingBudget GetBudget()
	{
		DX12ProfilingBudget budget;
		budget.rows = ClampInt(sBudgetRows.load(std::memory_order_relaxed),
			8, DX12ProfilingLayout::kMaxReportLines);
		budget.lineChars = ClampInt(sBudgetLineChars.load(std::memory_order_relaxed),
			40, DX12ProfilingLayout::kMaxColumnChars * DX12ProfilingLayout::kColumnCount);
		for (int i = 0; i < DX12ProfilingLayout::kColumnCount; ++i) {
			budget.columnChars[i] = ClampInt(
				sBudgetColumnChars[i].load(std::memory_order_relaxed),
				24, DX12ProfilingLayout::kMaxColumnChars);
		}
		return budget;
	}

	static void PublishBudget(const DX12ProfilingBudget &budget)
	{
		sBudgetRows.store(ClampInt(budget.rows, 8,
			DX12ProfilingLayout::kMaxReportLines), std::memory_order_relaxed);
		sBudgetLineChars.store(ClampInt(budget.lineChars, 40,
			DX12ProfilingLayout::kMaxColumnChars * DX12ProfilingLayout::kColumnCount),
			std::memory_order_relaxed);
		for (int i = 0; i < DX12ProfilingLayout::kColumnCount; ++i) {
			sBudgetColumnChars[i].store(ClampInt(budget.columnChars[i], 24,
				DX12ProfilingLayout::kMaxColumnChars), std::memory_order_relaxed);
		}
	}

	static void CycleMode()
	{
		LONG next = (sMode.load(std::memory_order_relaxed) + 1) %
			static_cast<LONG>(Mode::ModeCount);
		if (next == static_cast<LONG>(Mode::CtoWarning) && !HasCtoWarnings())
			next = (next + 1) % static_cast<LONG>(Mode::ModeCount);
		// Match DX11 AnalysePerf: cycling pages unfreezes the HUD, drops the
		// previous page's stale text, and requests an immediate summary refresh.
		sFrozen.store(0, std::memory_order_relaxed);
		ClearPublishedText();
		sMode.store(next, std::memory_order_relaxed);
		if (next != static_cast<LONG>(Mode::Off))
			sForceRefresh.store(1, std::memory_order_release);
		else
			sForceRefresh.store(0, std::memory_order_release);
	}

	static void ClearPublishedText()
	{
		AcquireSRWLockExclusive(&sLock);
		sText[0] = '\0';
		sLength = 0;
		InterlockedIncrement64(&sVersion);
		ReleaseSRWLockExclusive(&sLock);
	}

	static void RequestRefresh()
	{
		sForceRefresh.store(1, std::memory_order_release);
	}

	static bool ConsumeForceRefresh()
	{
		return sForceRefresh.exchange(0, std::memory_order_acq_rel) != 0;
	}

	static void SetCtoWarnings(std::vector<std::string> warnings)
	{
		AcquireSRWLockExclusive(&sCtoLock);
		sCtoWarnings = std::move(warnings);
		sHasCtoWarnings.store(!sCtoWarnings.empty(), std::memory_order_release);
		ReleaseSRWLockExclusive(&sCtoLock);
	}

	static void ClearCtoWarnings()
	{
		AcquireSRWLockExclusive(&sCtoLock);
		sCtoWarnings.clear();
		sHasCtoWarnings.store(false, std::memory_order_release);
		ReleaseSRWLockExclusive(&sCtoLock);
	}

	static bool HasCtoWarnings()
	{
		return sHasCtoWarnings.load(std::memory_order_acquire);
	}

	static void CopyCtoWarnings(std::vector<std::string> &out)
	{
		out.clear();
		AcquireSRWLockShared(&sCtoLock);
		out = sCtoWarnings;
		ReleaseSRWLockShared(&sCtoLock);
	}

	static void AddModOpShaderOverride(LONG64 delta = 1) { sModShaderOverrides.fetch_add(delta, std::memory_order_relaxed); }
	static void AddModOpTextureOverride(LONG64 delta = 1) { sModTextureOverrides.fetch_add(delta, std::memory_order_relaxed); }
	static void AddModOpCustomShader(LONG64 delta = 1) { sModCustomShaders.fetch_add(delta, std::memory_order_relaxed); }
	static void AddModOpCommandList(LONG64 delta = 1) { sModCommandLists.fetch_add(delta, std::memory_order_relaxed); }
	static void AddModOpResourceCopy(LONG64 delta = 1) { sModResourceCopies.fetch_add(delta, std::memory_order_relaxed); }
	static void SetImplicitPostCtoCount(LONG64 count) { sModImplicitPostCto.store(count, std::memory_order_relaxed); }

	static DX12ProfilingModSummary SnapshotModSummary()
	{
		DX12ProfilingModSummary s;
		s.shaderOverrideRuns = sModShaderOverrides.load(std::memory_order_relaxed);
		s.textureOverrideRuns = sModTextureOverrides.load(std::memory_order_relaxed);
		s.customShaderRuns = sModCustomShaders.load(std::memory_order_relaxed);
		s.commandListRuns = sModCommandLists.load(std::memory_order_relaxed);
		s.resourceCopyRuns = sModResourceCopies.load(std::memory_order_relaxed);
		s.implicitPostCtoCount = sModImplicitPostCto.load(std::memory_order_relaxed);
		return s;
	}

	static void ResetModSummary()
	{
		sModShaderOverrides.store(0, std::memory_order_relaxed);
		sModTextureOverrides.store(0, std::memory_order_relaxed);
		sModCustomShaders.store(0, std::memory_order_relaxed);
		sModCommandLists.store(0, std::memory_order_relaxed);
		sModResourceCopies.store(0, std::memory_order_relaxed);
		sModImplicitPostCto.store(0, std::memory_order_relaxed);
	}

	// Freezing keeps the report the screen is showing. The profiler keeps
	// sampling and the log keeps flowing; only the display stops changing, so
	// the numbers under the cursor do not move while they are being read.
	static void ToggleFreeze()
	{
		sFrozen.store(sFrozen.load(std::memory_order_relaxed) ? 0 : 1,
			std::memory_order_relaxed);
	}

	static const char *ModeName(Mode mode)
	{
		switch (mode) {
		case Mode::Overview:        return "Overview";
		case Mode::Buckets:         return "Buckets";
		case Mode::Counters:        return "Counters";
		case Mode::TopCommandLists: return "TopCommandLists";
		case Mode::TopCommands:     return "TopCommands";
		case Mode::CtoWarning:      return "CtoWarning";
		default:                    return "Off";
		}
	}

	// 1-based page number, 0 while the HUD is off. F11 walks the pages, so
	// "page 2/3" is the header's answer to "which one am I looking at".
	static int PageNumber(Mode mode)
	{
		const LONG raw = static_cast<LONG>(mode);
		return raw >= 1 && raw < static_cast<LONG>(Mode::ModeCount)
			? static_cast<int>(raw) : 0;
	}

	// --- hot-path flags mirror ----------------------------------------------
	// The header line must state which work the hooks are doing, which is the
	// DX12HotPathState::HookWorkFlags word. That header cannot be included from
	// here (DX12HotPathState pulls in DX12Diag, which includes this file), so
	// the word is mirrored on every publish instead - one relaxed store on a
	// path that already stores four atomics and only runs when the state
	// actually changed. Nothing reads this for control flow: it is display
	// data, and the profiler's own gates keep using the real word.
	static UINT64 HookWorkFlags()
	{
		return sHookWorkFlags.load(std::memory_order_relaxed);
	}

	static void PublishHookWorkFlags(UINT64 flags)
	{
		sHookWorkFlags.store(flags, std::memory_order_relaxed);
	}

	// --- report transport ----------------------------------------------------
	// Writer thread only. A frozen HUD keeps whatever the screen already shows.
	static void Publish(const char *text, size_t length)
	{
		if (!text || !length || IsFrozen())
			return;
		if (length >= kTextBytes)
			length = kTextBytes - 1;

		AcquireSRWLockExclusive(&sLock);
		memcpy(sText, text, length);
		sText[length] = '\0';
		sLength = length;
		// The version must move *after* the bytes, otherwise a consumer that
		// observes the new version could copy the previous report.
		InterlockedIncrement64(&sVersion);
		ReleaseSRWLockExclusive(&sLock);
	}

	// Render thread only. Returns false without touching the lock while the
	// published report is the one the caller already holds.
	static bool AcquireLatest(
		UINT64 *version, char *out, size_t outCapacity, size_t *outLength)
	{
		if (!version || !out || !outCapacity)
			return false;
		const LONG64 published = InterlockedCompareExchange64(&sVersion, 0, 0);
		if (published <= 0 || static_cast<UINT64>(published) == *version)
			return false;

		AcquireSRWLockShared(&sLock);
		// Holding the shared lock means the writer cannot be mid-copy, so the
		// length and the bytes are from the same report. The version stamped
		// on the caller is whatever the buffer currently holds, which is what
		// was just copied.
		size_t copy = sLength;
		if (copy >= outCapacity)
			copy = outCapacity - 1;
		if (copy)
			memcpy(out, sText, copy);
		out[copy] = '\0';
		if (outLength)
			*outLength = copy;
		*version = static_cast<UINT64>(
			InterlockedCompareExchange64(&sVersion, 0, 0));
		ReleaseSRWLockShared(&sLock);
		return true;
	}

	static UINT64 CurrentVersion()
	{
		const LONG64 value = InterlockedCompareExchange64(&sVersion, 0, 0);
		return value > 0 ? static_cast<UINT64>(value) : 0;
	}

	static size_t CopyCurrentReport(char *out, size_t outCapacity)
	{
		if (!out || outCapacity == 0)
			return 0;
		out[0] = '\0';
		AcquireSRWLockShared(&sLock);
		size_t copy = sLength;
		if (copy >= outCapacity)
			copy = outCapacity - 1;
		if (copy > 0)
			memcpy(out, sText, copy);
		out[copy] = '\0';
		ReleaseSRWLockShared(&sLock);
		return copy;
	}

	// Removes the internal 0x01..0x03 column-layout control bytes used by the
	// on-screen NativeOverlay renderer, replacing intra-line column breaks with
	// a plain-text separator (" | ") for log files and MCP text export.
	static std::string StripColumnMarkers(std::string_view raw)
	{
		std::string out;
		out.reserve(raw.size() + 64);
		bool lineHasText = false;
		bool pendingSep = false;
		for (char ch : raw) {
			const unsigned char u = static_cast<unsigned char>(ch);
			if (u >= DX12ProfilingLayout::kColumnMark &&
				u < DX12ProfilingLayout::kColumnMark + DX12ProfilingLayout::kColumnCount) {
				if (lineHasText)
					pendingSep = true;
				continue;
			}
			if (ch == '\r') {
				out.push_back('\r');
				continue;
			}
			if (ch == '\n') {
				out.push_back('\n');
				lineHasText = false;
				pendingSep = false;
				continue;
			}
			if (pendingSep) {
				out.append(" | ");
				pendingSep = false;
			}
			out.push_back(ch);
			lineHasText = true;
		}
		return out;
	}

	static LONG64 ElapsedUs(LARGE_INTEGER start) noexcept
	{
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		const LONG64 freq = QpcFrequency();
		if (freq <= 0 || now.QuadPart <= start.QuadPart)
			return 0;
		const LONG64 delta = now.QuadPart - start.QuadPart;
		return (delta * 1000000) / freq;
	}

	static void RecordCommandListSample(std::wstring_view name, LONG64 us)
	{
		RecordCommandListSample(name, us, us, false);
	}

	static void RecordCommandListSample(std::wstring_view name, LONG64 inclusiveUs, LONG64 exclusiveUs, bool post)
	{
		if (!IsCommandProfilingActive() || name.empty())
			return;
		std::string key;
		if (post) {
			key.reserve(name.size() + 5);
			key = "post ";
		}
		key += EncodeUtf8Safe(name);
		RecordCommandBucket(sCmdListLock, sCmdLists, key, inclusiveUs, exclusiveUs, post);
	}

	static void RecordCommandSample(std::wstring_view section, std::wstring_view rawLine, LONG64 us)
	{
		RecordCommandSample(section, rawLine, us, false);
	}

	static void RecordCommandSample(std::wstring_view section, std::wstring_view rawLine, LONG64 us, bool post)
	{
		if (!IsCommandProfilingActive() || rawLine.empty())
			return;
		std::string key;
		if (!section.empty()) {
			key = EncodeUtf8Safe(section);
			key += ": ";
		}
		key += EncodeUtf8Safe(rawLine);
		RecordCommandBucket(sCmdLock, sCommands, key, us, us, post);
	}

	static void DrainCommandLists(std::vector<DX12ProfilingCommandEntry> &out)
	{
		DrainCommandBuckets(sCmdListLock, sCmdLists, out);
	}

	static void DrainCommands(std::vector<DX12ProfilingCommandEntry> &out)
	{
		DrainCommandBuckets(sCmdLock, sCommands, out);
	}

	static void ClearCommandSamples()
	{
		AcquireSRWLockExclusive(&sCmdListLock);
		sCmdLists.clear();
		ReleaseSRWLockExclusive(&sCmdListLock);
		AcquireSRWLockExclusive(&sCmdLock);
		sCommands.clear();
		ReleaseSRWLockExclusive(&sCmdLock);
	}

private:
	// Encodes UTF-16 INI section/command text to UTF-8 while neutralizing ASCII
	// control bytes (< 32, including 0x01..0x03 column markers) and DEL (127).
	static std::string EncodeUtf8Safe(std::wstring_view text)
	{
		if (text.empty())
			return {};
		const int needed = WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
			nullptr, 0, nullptr, nullptr);
		if (needed <= 0)
			return {};
		std::string out(static_cast<size_t>(needed), '\0');
		const int written = WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
			out.data(), needed, nullptr, nullptr);
		if (written <= 0)
			return {};
		out.resize(static_cast<size_t>(written));
		for (char &ch : out) {
			const unsigned char uc = static_cast<unsigned char>(ch);
			if (uc < 32 || uc == 127)
				ch = ' ';
		}
		return out;
	}

	static LONG64 QpcFrequency() noexcept
	{
		static const LONG64 freq = []() noexcept -> LONG64 {
			LARGE_INTEGER f{};
			QueryPerformanceFrequency(&f);
			return f.QuadPart > 0 ? f.QuadPart : 1;
		}();
		return freq;
	}

	static void RecordCommandBucket(
		SRWLOCK &lock,
		std::unordered_map<std::string, DX12ProfilingCommandEntry> &map,
		const std::string &label,
		LONG64 inclusiveUs,
		LONG64 exclusiveUs,
		bool post)
	{
		if (inclusiveUs < 0)
			inclusiveUs = 0;
		if (exclusiveUs < 0)
			exclusiveUs = 0;
		if (exclusiveUs > inclusiveUs)
			exclusiveUs = inclusiveUs;
		AcquireSRWLockExclusive(&lock);
		auto &entry = map[label];
		if (entry.label.empty()) {
			entry.label = label;
			entry.post = post;
		}
		++entry.calls;
		entry.totalUs += inclusiveUs;
		entry.exclusiveUs += exclusiveUs;
		if (inclusiveUs > entry.maxUs)
			entry.maxUs = inclusiveUs;
		if (post) {
			++entry.postCalls;
			entry.postTotalUs += inclusiveUs;
		} else {
			++entry.preCalls;
			entry.preTotalUs += inclusiveUs;
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static void DrainCommandBuckets(
		SRWLOCK &lock,
		std::unordered_map<std::string, DX12ProfilingCommandEntry> &map,
		std::vector<DX12ProfilingCommandEntry> &out)
	{
		out.clear();
		std::unordered_map<std::string, DX12ProfilingCommandEntry> drained;
		AcquireSRWLockExclusive(&lock);
		drained.swap(map);
		ReleaseSRWLockExclusive(&lock);
		out.reserve(drained.size());
		for (auto &[k, v] : drained)
			out.push_back(std::move(v));
		std::sort(out.begin(), out.end(),
			[](const DX12ProfilingCommandEntry &a, const DX12ProfilingCommandEntry &b) {
				if (a.totalUs != b.totalUs)
					return a.totalUs > b.totalUs;
				return a.calls > b.calls;
			});
	}

	inline static SRWLOCK sCmdListLock = SRWLOCK_INIT;
	inline static std::unordered_map<std::string, DX12ProfilingCommandEntry> sCmdLists;
	inline static SRWLOCK sCmdLock = SRWLOCK_INIT;
	inline static std::unordered_map<std::string, DX12ProfilingCommandEntry> sCommands;
	inline static SRWLOCK sCtoLock = SRWLOCK_INIT;
	inline static std::vector<std::string> sCtoWarnings;
	inline static std::atomic<bool> sHasCtoWarnings{ false };
	inline static std::atomic<LONG64> sModShaderOverrides{ 0 };
	inline static std::atomic<LONG64> sModTextureOverrides{ 0 };
	inline static std::atomic<LONG64> sModCustomShaders{ 0 };
	inline static std::atomic<LONG64> sModCommandLists{ 0 };
	inline static std::atomic<LONG64> sModResourceCopies{ 0 };
	inline static std::atomic<LONG64> sModImplicitPostCto{ 0 };
	inline static SRWLOCK sLock = SRWLOCK_INIT;
	inline static char sText[kTextBytes] = {};
	inline static size_t sLength = 0;
	inline static volatile LONG64 sVersion = 0;
	inline static std::atomic<LONG> sMode{ static_cast<LONG>(Mode::Off) };
	inline static std::atomic<LONG> sFrozen{ 0 };
	inline static std::atomic<LONG> sForceRefresh{ 0 };
	inline static std::atomic<LONG64> sRefreshIntervalUs{ 0 };
	inline static std::atomic<UINT64> sHookWorkFlags{ 0 };
	// Measured screen budget, in rows and characters. See DX12ProfilingBudget.
	inline static std::atomic<int> sBudgetRows{ DX12ProfilingLayout::kDefaultReportRows };
	inline static std::atomic<int> sBudgetLineChars{ DX12ProfilingLayout::kDefaultLineChars };
	inline static std::atomic<int> sBudgetColumnChars[DX12ProfilingLayout::kColumnCount] = {
		{ DX12ProfilingLayout::kDefaultColumnChars[0] },
		{ DX12ProfilingLayout::kDefaultColumnChars[1] },
		{ DX12ProfilingLayout::kDefaultColumnChars[2] },
	};

	static int ClampInt(int value, int low, int high)
	{
		return value < low ? low : (value > high ? high : value);
	}
};

// Thread-local scoped profiler for TopCommandLists. Tracks both inclusive
// and exclusive CPU time (automatically subtracting nested child command list
// durations across executors) and separates pre vs post phases.
struct DX12CommandListProfileScope
{
	std::wstring_view name;
	LARGE_INTEGER start{};
	LONG64 childUs = 0;
	DX12CommandListProfileScope *parent = nullptr;
	bool post = false;
	bool active = false;

	explicit DX12CommandListProfileScope(std::wstring_view sectionName, bool isPost = false) noexcept
		: name(sectionName), post(isPost),
		  active(DX12ProfilingHud::IsCommandProfilingActive() && !sectionName.empty())
	{
		if (active) {
			parent = sCurrent;
			sCurrent = this;
			QueryPerformanceCounter(&start);
		}
	}

	~DX12CommandListProfileScope()
	{
		if (!active)
			return;
		const LONG64 elapsedUs = DX12ProfilingHud::ElapsedUs(start);
		const LONG64 exclUs = elapsedUs > childUs ? (elapsedUs - childUs) : 0;
		if (parent)
			parent->childUs += elapsedUs;
		sCurrent = parent;
		DX12ProfilingHud::RecordCommandListSample(name, elapsedUs, exclUs, post);
	}

	static std::wstring_view CurrentSection() noexcept
	{
		return sCurrent ? sCurrent->name : std::wstring_view{};
	}

	DX12CommandListProfileScope(const DX12CommandListProfileScope &) = delete;
	DX12CommandListProfileScope &operator=(const DX12CommandListProfileScope &) = delete;

private:
	inline static thread_local DX12CommandListProfileScope *sCurrent = nullptr;
};

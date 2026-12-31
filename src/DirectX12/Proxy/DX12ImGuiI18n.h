#pragma once

// Runtime non-invasive Dear ImGui UTF-8 localization hook for auxiliary graphics
// extension DLLs (e.g. OptiScaler-DLSS5, AMDNR, RedOtter) loaded via
// [System] extra_libraries:
// - Keeps upstream extension DLL binaries 100% unmodified on disk.
// - Activated only when a companion UTF-8 JSON dictionary (`pb_i18n.json`) is
//   present next to the loaded extension DLL.
// - Resolves ImFont::CalcTextSizeA and ImFont::RenderText dynamically via the
//   PE x64 Exception Directory (.pdata) and ButtonEx / RenderTextClippedEx
//   call-graph intersection (no hardcoded RVAs, no widget ImGuiID changes).

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class DX12ImGuiI18n
{
public:
	struct PrefixRule
	{
		std::string_view prefix;
		std::string_view replacePrefix;
		std::string_view suffix;
		std::string_view replaceSuffix;
	};

	struct ResolvedTargets
	{
		uint32_t calcTextSizeARva = 0;
		uint32_t calcTextSizeASize = 0;
		uint32_t renderTextRva = 0;
		uint32_t renderTextSize = 0;
	};

	static bool LoadDictionaryFromFile(const std::wstring &jsonPath, bool merge = false)
	{
		std::ifstream f(jsonPath, std::ios::binary);
		if (!f.is_open())
			return false;
		std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		return LoadDictionaryFromJsonUtf8(content, merge);
	}

	static bool LoadDictionaryFromJsonUtf8(std::string_view jsonText, bool merge = false)
	{
		if (jsonText.size() >= 3 &&
			static_cast<uint8_t>(jsonText[0]) == 0xEF &&
			static_cast<uint8_t>(jsonText[1]) == 0xBB &&
			static_cast<uint8_t>(jsonText[2]) == 0xBF) {
			jsonText.remove_prefix(3);
		}

		auto newArena = std::make_unique<std::deque<std::string>>();
		std::unordered_map<std::string_view, std::string_view> newExact;
		std::vector<PrefixRule> newPrefixes;
		std::vector<FragPair> newFragments;

		size_t pos = 0;
		SkipWs(jsonText, pos);
		if (pos >= jsonText.size() || jsonText[pos] != '{')
			return false;
		++pos;

		while (pos < jsonText.size()) {
			SkipWs(jsonText, pos);
			if (pos < jsonText.size() && jsonText[pos] == '}') {
				++pos;
				break;
			}
			std::string key;
			if (!ParseJsonString(jsonText, pos, key))
				return false;
			SkipWs(jsonText, pos);
			if (pos >= jsonText.size() || jsonText[pos] != ':')
				return false;
			++pos;
			SkipWs(jsonText, pos);

			if (key == "exact") {
				if (pos >= jsonText.size() || jsonText[pos] != '{')
					return false;
				++pos;
				while (pos < jsonText.size()) {
					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == '}') {
						++pos;
						break;
					}
					std::string enStr;
					std::string zhStr;
					if (!ParseJsonString(jsonText, pos, enStr))
						return false;
					SkipWs(jsonText, pos);
					if (pos >= jsonText.size() || jsonText[pos] != ':')
						return false;
					++pos;
					SkipWs(jsonText, pos);
					if (!ParseJsonString(jsonText, pos, zhStr))
						return false;

					if (!enStr.empty() && !zhStr.empty()) {
						newArena->push_back(std::move(enStr));
						const std::string_view kView(newArena->back());
						newArena->push_back(std::move(zhStr));
						const std::string_view vView(newArena->back());
						newExact[kView] = vView;
					}

					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == ',')
						++pos;
				}
			} else if (key == "prefixRules") {
				if (pos >= jsonText.size() || jsonText[pos] != '[')
					return false;
				++pos;
				while (pos < jsonText.size()) {
					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == ']') {
						++pos;
						break;
					}
					if (pos >= jsonText.size() || jsonText[pos] != '{')
						return false;
					++pos;

					std::string pfx, repPfx, sfx, repSfx;
					while (pos < jsonText.size()) {
						SkipWs(jsonText, pos);
						if (pos < jsonText.size() && jsonText[pos] == '}') {
							++pos;
							break;
						}
						std::string rKey;
						if (!ParseJsonString(jsonText, pos, rKey))
							return false;
						SkipWs(jsonText, pos);
						if (pos >= jsonText.size() || jsonText[pos] != ':')
							return false;
						++pos;
						SkipWs(jsonText, pos);

						if (rKey == "prefix" || rKey == "replace" ||
							rKey == "suffix" || rKey == "replace_suffix") {
							std::string rVal;
							if (!ParseJsonString(jsonText, pos, rVal))
								return false;
							if (rKey == "prefix")
								pfx = std::move(rVal);
							else if (rKey == "replace")
								repPfx = std::move(rVal);
							else if (rKey == "suffix")
								sfx = std::move(rVal);
							else if (rKey == "replace_suffix")
								repSfx = std::move(rVal);
						} else {
							if (!SkipJsonValue(jsonText, pos))
								return false;
						}

						SkipWs(jsonText, pos);
						if (pos < jsonText.size() && jsonText[pos] == ',')
							++pos;
					}

					if (!pfx.empty() && !repPfx.empty()) {
						PrefixRule rule{};
						newArena->push_back(std::move(pfx));
						rule.prefix = newArena->back();
						newArena->push_back(std::move(repPfx));
						rule.replacePrefix = newArena->back();
						if (!sfx.empty()) {
							newArena->push_back(std::move(sfx));
							rule.suffix = newArena->back();
						}
						if (!repSfx.empty()) {
							newArena->push_back(std::move(repSfx));
							rule.replaceSuffix = newArena->back();
						}
						newPrefixes.push_back(rule);
					}

					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == ',')
						++pos;
				}
			} else if (key == "fragments" || key == "inlineFragments") {
				if (pos >= jsonText.size() || jsonText[pos] != '{')
					return false;
				++pos;
				while (pos < jsonText.size()) {
					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == '}') {
						++pos;
						break;
					}
					std::string srcStr;
					std::string dstStr;
					if (!ParseJsonString(jsonText, pos, srcStr))
						return false;
					SkipWs(jsonText, pos);
					if (pos >= jsonText.size() || jsonText[pos] != ':')
						return false;
					++pos;
					SkipWs(jsonText, pos);
					if (!ParseJsonString(jsonText, pos, dstStr))
						return false;

					if (!srcStr.empty() && !dstStr.empty()) {
						newArena->push_back(std::move(srcStr));
						const std::string_view sView(newArena->back());
						newArena->push_back(std::move(dstStr));
						const std::string_view dView(newArena->back());
						newFragments.push_back({ sView, dView });
					}

					SkipWs(jsonText, pos);
					if (pos < jsonText.size() && jsonText[pos] == ',')
						++pos;
				}
			} else {
				if (!SkipJsonValue(jsonText, pos))
					return false;
			}

			SkipWs(jsonText, pos);
			if (pos < jsonText.size() && jsonText[pos] == ',')
				++pos;
		}

		if (newExact.empty() && newPrefixes.empty() && newFragments.empty())
			return false;

		AcquireSRWLockExclusive(&sLock);
		if (!merge) {
			// Preserve old arenas alive so any in-flight string_views never dangle.
			for (auto &arena : sArenas)
				sRetiredArenas.push_back(std::move(arena));
			sArenas.clear();
			sExactMap = std::move(newExact);
			sPrefixRules = std::move(newPrefixes);
			sFragments = std::move(newFragments);
			sLoadedDictPaths.clear();
		} else {
			for (const auto &[k, v] : newExact)
				sExactMap[k] = v;
			for (const auto &rule : newPrefixes) {
				const bool dup = std::any_of(sPrefixRules.begin(), sPrefixRules.end(),
					[&](const PrefixRule &e) {
						return e.prefix == rule.prefix && e.suffix == rule.suffix;
					});
				if (!dup)
					sPrefixRules.push_back(rule);
			}
			for (const auto &frag : newFragments) {
				const bool dup = std::any_of(sFragments.begin(), sFragments.end(),
					[&](const FragPair &e) { return e.source == frag.source; });
				if (!dup)
					sFragments.push_back(frag);
			}
		}
		sArenas.push_back(std::move(newArena));
		sDictionaryReady.store(true, std::memory_order_release);
		ReleaseSRWLockExclusive(&sLock);
		return true;
	}

	static void ResetForTests()
	{
		AcquireSRWLockExclusive(&sLock);
		for (auto &arena : sArenas)
			sRetiredArenas.push_back(std::move(arena));
		sArenas.clear();
		sExactMap.clear();
		sPrefixRules.clear();
		sFragments.clear();
		sLoadedDictPaths.clear();
		sDictionaryReady.store(false, std::memory_order_release);
		ReleaseSRWLockExclusive(&sLock);
	}

	static bool TranslateSpan(
		const char *textBegin,
		const char *textEnd,
		const char *&outBegin,
		const char *&outEnd) noexcept
	{
		if (!textBegin || !sDictionaryReady.load(std::memory_order_acquire))
			return false;
		if (textEnd && textEnd <= textBegin)
			return false;

		const size_t len = textEnd ? static_cast<size_t>(textEnd - textBegin) : std::strlen(textBegin);
		if (len < 2 || len > 900)
			return false;

		bool hasAsciiAlpha = false;
		for (size_t i = 0; i < len; ++i) {
			const uint8_t ch = static_cast<uint8_t>(textBegin[i]);
			if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))
				hasAsciiAlpha = true;
			else if (ch >= 0xE4 && ch <= 0xE9)
				return false; // Already contains CJK UTF-8 bytes; never double-translate
		}
		if (!hasAsciiAlpha)
			return false;

		const std::string_view sv(textBegin, len);

		AcquireSRWLockShared(&sLock);
		// 1. Exact O(1) lookup
		const auto it = sExactMap.find(sv);
		if (it != sExactMap.end()) {
			outBegin = it->second.data();
			outEnd = outBegin + it->second.size();
			ReleaseSRWLockShared(&sLock);
			return true;
		}

		// 2. Leading/trailing space-trimmed exact lookup
		size_t lead = 0;
		while (lead < len && sv[lead] == ' ')
			++lead;
		size_t trail = len;
		while (trail > lead && sv[trail - 1] == ' ')
			--trail;
		if ((lead > 0 || trail < len) && (trail - lead) >= 2) {
			const std::string_view core = sv.substr(lead, trail - lead);
			const auto itTrim = sExactMap.find(core);
			if (itTrim != sExactMap.end()) {
				const size_t total = lead + itTrim->second.size() + (len - trail);
				if (total < kTlsScratchCapacity) {
					char *buf = NextTlsScratch();
					if (lead > 0)
						std::memset(buf, ' ', lead);
					std::memcpy(buf + lead, itTrim->second.data(), itTrim->second.size());
					if (trail < len)
						std::memset(buf + lead + itTrim->second.size(), ' ', len - trail);
					buf[total] = '\0';
					outBegin = buf;
					outEnd = buf + total;
					ReleaseSRWLockShared(&sLock);
					return true;
				}
			}
		}

		// 3. Dynamic prefix/suffix rules (e.g. "Frame time: 5.99 ms / 167.0 fps")
		for (const PrefixRule &rule : sPrefixRules) {
			if (sv.size() < rule.prefix.size() + rule.suffix.size())
				continue;
			if (sv.compare(0, rule.prefix.size(), rule.prefix) != 0)
				continue;
			if (!rule.suffix.empty() &&
				sv.compare(sv.size() - rule.suffix.size(), rule.suffix.size(), rule.suffix) != 0) {
				continue;
			}

			const std::string_view mid = sv.substr(
				rule.prefix.size(),
				sv.size() - rule.prefix.size() - rule.suffix.size());

			char *buf = NextTlsScratch();
			size_t written = 0;
			auto append = [&](std::string_view part) -> bool {
				if (written + part.size() >= kTlsScratchCapacity)
					return false;
				std::memcpy(buf + written, part.data(), part.size());
				written += part.size();
				return true;
			};

			if (!append(rule.replacePrefix) ||
				!AppendWithInlineFragments(mid, buf, written) ||
				!append(rule.replaceSuffix)) {
				ReleaseSRWLockShared(&sLock);
				return false;
			}
			buf[written] = '\0';
			outBegin = buf;
			outEnd = buf + written;
			ReleaseSRWLockShared(&sLock);
			return true;
		}

		ReleaseSRWLockShared(&sLock);
		return false;
	}

	static bool ResolveMappedModuleTargets(const uint8_t *base, size_t mappedSize, ResolvedTargets &outTargets) noexcept
	{
		outTargets = {};
		if (!base || mappedSize < 0x1000)
			return false;

		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
			dos->e_lfanew > 0x10000 ||
			static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > mappedSize) {
			return false;
		}

		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE ||
			nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
			return false;
		}

		const size_t imageSize = (std::min)(mappedSize, static_cast<size_t>(nt->OptionalHeader.SizeOfImage));
		const auto &excDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
		if (excDir.VirtualAddress == 0 || excDir.Size < 12 ||
			static_cast<size_t>(excDir.VirtualAddress) + excDir.Size > imageSize) {
			return false;
		}

		std::vector<RawUnwindEntry> rawEntries;
		rawEntries.reserve(excDir.Size / 12);

		for (uint32_t off = 0; off + 12 <= excDir.Size; off += 12) {
			uint32_t b = 0, e = 0, u = 0;
			std::memcpy(&b, base + excDir.VirtualAddress + off, 4);
			std::memcpy(&e, base + excDir.VirtualAddress + off + 4, 4);
			std::memcpy(&u, base + excDir.VirtualAddress + off + 8, 4);
			if (b == 0 || e <= b || e > imageSize)
				continue;
			bool isChain = (u & 1u) != 0;
			const uint32_t uRva = u & ~1u;
			if (!isChain && uRva < imageSize) {
				const uint8_t flags = static_cast<uint8_t>((base[uRva] >> 3) & 0x1F);
				isChain = (flags & 0x4u) != 0; // UNW_FLAG_CHAININFO
			}
			rawEntries.push_back({ b, e, isChain });
		}
		if (rawEntries.empty())
			return false;

		std::sort(rawEntries.begin(), rawEntries.end(),
			[](const RawUnwindEntry &a, const RawUnwindEntry &b) { return a.begin < b.begin; });

		std::vector<FuncSpan> funcs;
		funcs.reserve(rawEntries.size());
		for (const auto &entry : rawEntries) {
			if (!entry.chained || funcs.empty()) {
				funcs.push_back({ entry.begin, entry.end });
			} else {
				if (entry.end > funcs.back().end)
					funcs.back().end = entry.end;
			}
		}

		auto findFuncEnd = [&](uint32_t beginRva) -> uint32_t {
			const auto it = std::lower_bound(funcs.begin(), funcs.end(), beginRva,
				[](const FuncSpan &f, uint32_t val) { return f.begin < val; });
			if (it != funcs.end() && it->begin == beginRva)
				return it->end;
			return 0;
		};

		auto collectCalls = [&](uint32_t startRva, uint32_t endRva) -> std::vector<uint32_t> {
			std::vector<uint32_t> out;
			if (endRva <= startRva || endRva - startRva < 5 || endRva > imageSize)
				return out;
			for (uint32_t rva = startRva; rva <= endRva - 5; ++rva) {
				const uint8_t op = base[rva];
				if (op != 0xE8 && op != 0xE9)
					continue;
				int32_t disp = 0;
				std::memcpy(&disp, base + rva + 1, 4);
				const int64_t tgt64 = static_cast<int64_t>(rva) + 5 + disp;
				if (tgt64 <= 0 || tgt64 >= static_cast<int64_t>(imageSize))
					continue;
				const uint32_t tgt = static_cast<uint32_t>(tgt64);
				if (findFuncEnd(tgt) != 0 &&
					std::find(out.begin(), out.end(), tgt) == out.end()) {
					out.push_back(tgt);
				}
			}
			return out;
		};

		const auto *secFirst = IMAGE_FIRST_SECTION(nt);
		const uint16_t secCount = nt->FileHeader.NumberOfSections;
		if (static_cast<const uint8_t *>(reinterpret_cast<const void *>(secFirst + secCount)) > base + mappedSize)
			return false;

		auto findAnchorXref = [&](const char *needle, size_t needleLen) -> uint32_t {
			for (uint16_t s = 0; s < secCount; ++s) {
				const auto &sec = secFirst[s];
				if ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 ||
					(sec.Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
					(sec.Characteristics & IMAGE_SCN_MEM_DISCARDABLE) != 0) {
					continue;
				}
				const uint32_t vStart = sec.VirtualAddress;
				const uint32_t vSize = sec.Misc.VirtualSize ? sec.Misc.VirtualSize : sec.SizeOfRawData;
				if (vStart >= imageSize || vSize < needleLen)
					continue;
				const size_t vEnd = (std::min)(imageSize, static_cast<size_t>(vStart) + vSize);
				for (size_t cur = vStart; cur + needleLen <= vEnd; ++cur) {
					if ((cur != vStart && base[cur - 1] != 0) ||
						std::memcmp(base + cur, needle, needleLen) != 0) {
						continue;
					}
					const uint32_t anchorRva = static_cast<uint32_t>(cur);
					for (uint16_t cs = 0; cs < secCount; ++cs) {
						const auto &csec = secFirst[cs];
						if ((csec.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 ||
							(csec.Characteristics & IMAGE_SCN_MEM_DISCARDABLE) != 0) {
							continue;
						}
						const uint32_t cStart = csec.VirtualAddress;
						const uint32_t cSize = csec.Misc.VirtualSize ? csec.Misc.VirtualSize : csec.SizeOfRawData;
						if (cStart >= imageSize || cSize < 16)
							continue;
						const size_t cEnd = (std::min)(imageSize, static_cast<size_t>(cStart) + cSize);
						for (size_t c = cStart; c + 7 <= cEnd; ++c) {
							const uint8_t b0 = base[c];
							const uint8_t b1 = base[c + 1];
							const uint8_t b2 = base[c + 2];
							if ((b0 == 0x48 || b0 == 0x4C) && b1 == 0x8D && (b2 & 0xC7) == 0x05) {
								int32_t disp = 0;
								std::memcpy(&disp, base + c + 3, 4);
								const int64_t target = static_cast<int64_t>(c) + 7 + disp;
								if (target == static_cast<int64_t>(anchorRva))
									return static_cast<uint32_t>(c);
							}
						}
					}
				}
			}
			return 0;
		};

		uint32_t xrefRva = findAnchorXref("Open Wiki\0", 10);
		if (xrefRva == 0)
			xrefRva = findAnchorXref("Save Settings\0", 14);
		if (xrefRva == 0)
			return false;

		const auto nearCalls = collectCalls(xrefRva + 7, (std::min)(static_cast<uint32_t>(imageSize), xrefRva + 56));
		if (nearCalls.empty())
			return false;

		uint32_t btnFn = nearCalls[0];
		auto filterMinSize = [&](const std::vector<uint32_t> &list, uint32_t minBytes) {
			std::vector<uint32_t> filtered;
			for (uint32_t fn : list) {
				const uint32_t end = findFuncEnd(fn);
				if (end > fn && (end - fn) >= minBytes)
					filtered.push_back(fn);
			}
			return filtered;
		};

		std::vector<uint32_t> bCalls = filterMinSize(collectCalls(btnFn, findFuncEnd(btnFn)), 48);
		if (bCalls.size() == 1) {
			btnFn = bCalls[0];
			bCalls = filterMinSize(collectCalls(btnFn, findFuncEnd(btnFn)), 48);
		}
		if (bCalls.size() < 3)
			return false;

		for (auto it = bCalls.rbegin(); it != bCalls.rend(); ++it) {
			const uint32_t rtcCand = *it;
			std::vector<uint32_t> rtceCandidates = { rtcCand };
			const auto subRtc = collectCalls(rtcCand, findFuncEnd(rtcCand));
			rtceCandidates.insert(rtceCandidates.end(), subRtc.begin(), subRtc.end());

			for (uint32_t rtceCand : rtceCandidates) {
				const uint32_t rtceEnd = findFuncEnd(rtceCand);
				if (rtceEnd <= rtceCand || (rtceEnd - rtceCand) < 250)
					continue;
				const auto rtceCalls = filterMinSize(collectCalls(rtceCand, rtceEnd), 80);
				if (rtceCalls.size() < 2)
					continue;

				uint32_t calcFn = 0;
				for (uint32_t bc : bCalls) {
					if ((findFuncEnd(bc) - bc) >= 100 &&
						std::find(rtceCalls.begin(), rtceCalls.end(), bc) != rtceCalls.end()) {
						calcFn = bc;
						break;
					}
				}
				if (calcFn == 0)
					continue;

				uint32_t renderFn = rtceCalls.back();
				if (std::abs(static_cast<int64_t>(renderFn) - static_cast<int64_t>(calcFn)) > 0x8000 ||
					(findFuncEnd(renderFn) - renderFn) < 600) {
					const auto subRender = collectCalls(renderFn, findFuncEnd(renderFn));
					for (auto sr = subRender.rbegin(); sr != subRender.rend(); ++sr) {
						const uint32_t srLen = findFuncEnd(*sr) - *sr;
						if (srLen >= 600 && srLen <= 8000) {
							renderFn = *sr;
							break;
						}
					}
				}
				if ((findFuncEnd(calcFn) - calcFn) < 280 ||
					std::abs(static_cast<int64_t>(renderFn) - static_cast<int64_t>(calcFn)) > 0x8000) {
					const auto subCalc = collectCalls(calcFn, findFuncEnd(calcFn));
					for (auto sc = subCalc.rbegin(); sc != subCalc.rend(); ++sc) {
						const uint32_t scLen = findFuncEnd(*sc) - *sc;
						if (scLen >= 280 && scLen <= 4000 &&
							std::abs(static_cast<int64_t>(renderFn) - static_cast<int64_t>(*sc)) <= 0x8000) {
							calcFn = *sc;
							break;
						}
					}
				}

				const uint32_t calcLen = findFuncEnd(calcFn) - calcFn;
				const uint32_t renderLen = findFuncEnd(renderFn) - renderFn;
				if (calcFn != renderFn &&
					calcLen >= 280 && calcLen <= 4000 &&
					renderLen >= 600 && renderLen <= 8000 &&
					std::abs(static_cast<int64_t>(renderFn) - static_cast<int64_t>(calcFn)) <= 0x8000) {
					outTargets.calcTextSizeARva = calcFn;
					outTargets.calcTextSizeASize = calcLen;
					outTargets.renderTextRva = renderFn;
					outTargets.renderTextSize = renderLen;
					return true;
				}
			}
		}

		return false;
	}

	static bool TryInstallForLoadedModule(HMODULE mod, const std::wstring &modulePath)
	{
		if (!mod || modulePath.empty())
			return false;

		const size_t sep = modulePath.find_last_of(L"\\/");
		if (sep == std::wstring::npos)
			return false;
		const std::wstring dictPath = modulePath.substr(0, sep + 1) + L"pb_i18n.json";
		if (GetFileAttributesW(dictPath.c_str()) == INVALID_FILE_ATTRIBUTES)
			return false;

		bool dictAlreadyLoaded = false;
		{
			AcquireSRWLockShared(&sLock);
			for (const auto &loaded : sLoadedDictPaths) {
				if (_wcsicmp(loaded.c_str(), dictPath.c_str()) == 0) {
					dictAlreadyLoaded = true;
					break;
				}
			}
			ReleaseSRWLockShared(&sLock);
		}
		if (!dictAlreadyLoaded) {
			const bool merge = sDictionaryReady.load(std::memory_order_acquire);
			if (!LoadDictionaryFromFile(dictPath, merge)) {
				if (!merge)
					return false;
			} else {
				AcquireSRWLockExclusive(&sLock);
				sLoadedDictPaths.push_back(dictPath);
				ReleaseSRWLockExclusive(&sLock);
			}
		}
		if (!sDictionaryReady.load(std::memory_order_acquire))
			return false;

		const auto *base = reinterpret_cast<const uint8_t *>(mod);
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000)
			return false;
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE ||
			nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
			return false;
		}

		ResolvedTargets targets{};
		if (!ResolveMappedModuleTargets(base, nt->OptionalHeader.SizeOfImage, targets))
			return false;

		AcquireSRWLockExclusive(&sHookLock);
		for (size_t i = 0; i < kMaxSlots; ++i) {
			if (sSlots[i].mod == mod) {
				ReleaseSRWLockExclusive(&sHookLock);
				return true;
			}
		}

		int slotIdx = -1;
		for (size_t i = 0; i < kMaxSlots; ++i) {
			if (sSlots[i].mod == nullptr) {
				slotIdx = static_cast<int>(i);
				break;
			}
		}
		if (slotIdx < 0) {
			ReleaseSRWLockExclusive(&sHookLock);
			return false;
		}

		const MH_STATUS mhInit = MH_Initialize();
		if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
			ReleaseSRWLockExclusive(&sHookLock);
			return false;
		}

		void *calcTarget = const_cast<uint8_t *>(base + targets.calcTextSizeARva);
		void *renderTarget = const_cast<uint8_t *>(base + targets.renderTextRva);
		void *calcDetour = GetCalcDetour(slotIdx);
		void *renderDetour = GetRenderDetour(slotIdx);

		void *origCalc = nullptr;
		void *origRender = nullptr;
		if (MH_CreateHook(calcTarget, calcDetour, &origCalc) != MH_OK) {
			ReleaseSRWLockExclusive(&sHookLock);
			return false;
		}
		if (MH_CreateHook(renderTarget, renderDetour, &origRender) != MH_OK) {
			MH_RemoveHook(calcTarget);
			ReleaseSRWLockExclusive(&sHookLock);
			return false;
		}

		sSlots[slotIdx].origCalc = reinterpret_cast<PFN_ImFont_CalcTextSizeA>(origCalc);
		sSlots[slotIdx].origRender = reinterpret_cast<PFN_ImFont_RenderText>(origRender);

		if (MH_EnableHook(calcTarget) != MH_OK || MH_EnableHook(renderTarget) != MH_OK) {
			MH_DisableHook(calcTarget);
			MH_DisableHook(renderTarget);
			MH_RemoveHook(calcTarget);
			MH_RemoveHook(renderTarget);
			sSlots[slotIdx].mod = nullptr;
			ReleaseSRWLockExclusive(&sHookLock);
			return false;
		}

		sSlots[slotIdx].mod = mod;
		sHookedModuleCount.fetch_add(1, std::memory_order_relaxed);
		ReleaseSRWLockExclusive(&sHookLock);
		return true;
	}

	static uint32_t HookedModuleCount() noexcept
	{
		return sHookedModuleCount.load(std::memory_order_acquire);
	}

private:
	struct RawUnwindEntry
	{
		uint32_t begin;
		uint32_t end;
		bool chained;
	};

	struct FuncSpan
	{
		uint32_t begin;
		uint32_t end;
	};

	struct FragPair
	{
		std::string_view source;
		std::string_view replacement;
	};

	struct ImVec2Pod { float x; float y; };
	struct ImVec4Pod { float x; float y; float z; float w; };

	using PFN_ImFont_CalcTextSizeA = ImVec2Pod *(__fastcall *)(
		void *thisFont,
		ImVec2Pod *outRet,
		float size,
		float maxWidth,
		float wrapWidth,
		const char *textBegin,
		const char *textEnd,
		const char **remaining);

	using PFN_ImFont_RenderText = void(__fastcall *)(
		void *thisFont,
		void *drawList,
		float size,
		const ImVec2Pod *pos,
		uint32_t col,
		const ImVec4Pod *clipRect,
		const char *textBegin,
		const char *textEnd,
		float wrapWidth,
		bool cpuFineClip);

	struct HookSlot
	{
		HMODULE mod = nullptr;
		PFN_ImFont_CalcTextSizeA origCalc = nullptr;
		PFN_ImFont_RenderText origRender = nullptr;
	};

	static constexpr size_t kMaxSlots = 4;
	static constexpr size_t kTlsScratchRing = 4;
	static constexpr size_t kTlsScratchCapacity = 1024;

	inline static SRWLOCK sLock = SRWLOCK_INIT;
	inline static SRWLOCK sHookLock = SRWLOCK_INIT;
	inline static std::atomic<bool> sDictionaryReady{ false };
	inline static std::atomic<uint32_t> sHookedModuleCount{ 0 };
	inline static std::vector<std::unique_ptr<std::deque<std::string>>> sArenas;
	inline static std::vector<std::unique_ptr<std::deque<std::string>>> sRetiredArenas;
	inline static std::unordered_map<std::string_view, std::string_view> sExactMap;
	inline static std::vector<PrefixRule> sPrefixRules;
	inline static std::vector<FragPair> sFragments;
	inline static std::vector<std::wstring> sLoadedDictPaths;
	inline static HookSlot sSlots[kMaxSlots]{};

	static char *NextTlsScratch() noexcept
	{
		thread_local char tlsRing[kTlsScratchRing][kTlsScratchCapacity]{};
		thread_local uint32_t tlsIdx = 0;
		char *slot = tlsRing[tlsIdx & (kTlsScratchRing - 1)];
		++tlsIdx;
		return slot;
	}

	static bool AppendWithInlineFragments(std::string_view src, char *buf, size_t &written) noexcept
	{
		size_t i = 0;
		while (i < src.size()) {
			bool matched = false;
			for (const auto &fp : sFragments) {
				if (i + fp.source.size() <= src.size() &&
					src.compare(i, fp.source.size(), fp.source) == 0) {
					if (written + fp.replacement.size() >= kTlsScratchCapacity)
						return false;
					std::memcpy(buf + written, fp.replacement.data(), fp.replacement.size());
					written += fp.replacement.size();
					i += fp.source.size();
					matched = true;
					break;
				}
			}
			if (!matched) {
				if (written + 1 >= kTlsScratchCapacity)
					return false;
				buf[written++] = src[i++];
			}
		}
		return true;
	}

	template <int Slot>
	static ImVec2Pod *__fastcall DetourCalcTextSizeA(
		void *thisFont,
		ImVec2Pod *outRet,
		float size,
		float maxWidth,
		float wrapWidth,
		const char *textBegin,
		const char *textEnd,
		const char **remaining)
	{
		auto orig = sSlots[Slot].origCalc;
		if (remaining == nullptr && textBegin != nullptr) {
			const char *trBegin = nullptr;
			const char *trEnd = nullptr;
			if (TranslateSpan(textBegin, textEnd, trBegin, trEnd)) {
				return orig(thisFont, outRet, size, maxWidth, wrapWidth, trBegin, trEnd, nullptr);
			}
		}
		return orig(thisFont, outRet, size, maxWidth, wrapWidth, textBegin, textEnd, remaining);
	}

	template <int Slot>
	static void __fastcall DetourRenderText(
		void *thisFont,
		void *drawList,
		float size,
		const ImVec2Pod *pos,
		uint32_t col,
		const ImVec4Pod *clipRect,
		const char *textBegin,
		const char *textEnd,
		float wrapWidth,
		bool cpuFineClip)
	{
		auto orig = sSlots[Slot].origRender;
		if (textBegin != nullptr) {
			const char *trBegin = nullptr;
			const char *trEnd = nullptr;
			if (TranslateSpan(textBegin, textEnd, trBegin, trEnd)) {
				orig(thisFont, drawList, size, pos, col, clipRect, trBegin, trEnd, wrapWidth, cpuFineClip);
				return;
			}
		}
		orig(thisFont, drawList, size, pos, col, clipRect, textBegin, textEnd, wrapWidth, cpuFineClip);
	}

	static void *GetCalcDetour(int slot) noexcept
	{
		switch (slot) {
		case 0: return reinterpret_cast<void *>(&DetourCalcTextSizeA<0>);
		case 1: return reinterpret_cast<void *>(&DetourCalcTextSizeA<1>);
		case 2: return reinterpret_cast<void *>(&DetourCalcTextSizeA<2>);
		default: return reinterpret_cast<void *>(&DetourCalcTextSizeA<3>);
		}
	}

	static void *GetRenderDetour(int slot) noexcept
	{
		switch (slot) {
		case 0: return reinterpret_cast<void *>(&DetourRenderText<0>);
		case 1: return reinterpret_cast<void *>(&DetourRenderText<1>);
		case 2: return reinterpret_cast<void *>(&DetourRenderText<2>);
		default: return reinterpret_cast<void *>(&DetourRenderText<3>);
		}
	}

	static void SkipWs(std::string_view s, size_t &pos) noexcept
	{
		while (pos < s.size()) {
			const char c = s[pos];
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
				++pos;
			else
				break;
		}
	}

	static void AppendUtf8Codepoint(uint32_t cp, std::string &out)
	{
		if (cp <= 0x7F) {
			out.push_back(static_cast<char>(cp));
		} else if (cp <= 0x7FF) {
			out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
			out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
		} else if (cp <= 0xFFFF) {
			out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
			out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
		} else if (cp <= 0x10FFFF) {
			out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
			out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
		}
	}

	static bool ParseHex4(std::string_view s, size_t &pos, uint32_t &outVal) noexcept
	{
		if (pos + 4 > s.size())
			return false;
		uint32_t val = 0;
		for (int i = 0; i < 4; ++i) {
			const char c = s[pos++];
			val <<= 4;
			if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
			else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(10 + c - 'a');
			else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(10 + c - 'A');
			else return false;
		}
		outVal = val;
		return true;
	}

	static bool ParseJsonString(std::string_view s, size_t &pos, std::string &out)
	{
		out.clear();
		if (pos >= s.size() || s[pos] != '"')
			return false;
		++pos;
		while (pos < s.size()) {
			const char c = s[pos++];
			if (c == '"')
				return true;
			if (c == '\\') {
				if (pos >= s.size())
					return false;
				const char esc = s[pos++];
				switch (esc) {
				case '"': out.push_back('"'); break;
				case '\\': out.push_back('\\'); break;
				case '/': out.push_back('/'); break;
				case 'b': out.push_back('\b'); break;
				case 'f': out.push_back('\f'); break;
				case 'n': out.push_back('\n'); break;
				case 'r': out.push_back('\r'); break;
				case 't': out.push_back('\t'); break;
				case 'u': {
					uint32_t cp = 0;
					if (!ParseHex4(s, pos, cp))
						return false;
					if (cp >= 0xDC00 && cp <= 0xDFFF)
						return false; // Unpaired low surrogate
					if (cp >= 0xD800 && cp <= 0xDBFF) {
						if (pos + 6 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u')
							return false; // Unpaired high surrogate
						pos += 2;
						uint32_t low = 0;
						if (!ParseHex4(s, pos, low) || low < 0xDC00 || low > 0xDFFF)
							return false;
						cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
					}
					AppendUtf8Codepoint(cp, out);
					break;
				}
				default:
					out.push_back(esc);
					break;
				}
			} else {
				out.push_back(c);
			}
		}
		return false;
	}

	static bool SkipJsonValue(std::string_view s, size_t &pos)
	{
		SkipWs(s, pos);
		if (pos >= s.size())
			return false;
		const char c = s[pos];
		if (c == '"') {
			std::string dummy;
			return ParseJsonString(s, pos, dummy);
		}
		if (c == '{' || c == '[') {
			const char open = c;
			const char close = (c == '{') ? '}' : ']';
			++pos;
			int depth = 1;
			while (pos < s.size() && depth > 0) {
				if (s[pos] == '"') {
					std::string dummy;
					if (!ParseJsonString(s, pos, dummy))
						return false;
					continue;
				}
				if (s[pos] == open)
					++depth;
				else if (s[pos] == close)
					--depth;
				++pos;
			}
			return depth == 0;
		}
		while (pos < s.size() && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' &&
			s[pos] != ' ' && s[pos] != '\t' && s[pos] != '\r' && s[pos] != '\n') {
			++pos;
		}
		return true;
	}
};

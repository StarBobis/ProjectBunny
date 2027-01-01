#include "DX12DxilPsEpilogue.h"
#include "DX12DxilDisassembly.h"
#include "DX12DxilInlineSplicer.h"
#include "DX12ShaderModelParse.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace {

struct FmulBinaryDef {
	std::string lhs;
	std::string opA;
	std::string opB;
};

struct StoreOutputLine {
	size_t lineStart = 0;
	size_t lineEnd = 0;
	uint32_t sigId = 0;
	uint32_t row = 0;
	uint8_t col = 0;
	std::string valueToken;
	std::string indent;
};

struct EpilogueCacheKey {
	uint64_t origShaderHash = 0;
	size_t origShaderSize = 0;
	std::wstring lowerPath;
	uint64_t fileSize = 0;
	uint64_t lastWriteTicks = 0;
	uint64_t inlineBlobsHash = 0;
	int iniParamsReg = 120;

	auto operator<=>(const EpilogueCacheKey &) const = default;
};

struct PendingTextEdit {
	size_t start = 0;
	size_t end = 0;
	int order = 0;
	std::string replacement;
};

struct ParsedFnLine {
	size_t lineStart = 0;
	size_t lineEnd = 0;
	size_t blockId = 0;
	std::string raw;
	std::string indent;
};

struct ResolvedTexSampleInfo {
	bool found = false;
	size_t sampleLineIdx = 0;
	size_t sampleBlockId = 0;
	std::string sampleSsa;
	std::string srvHandle;
	std::string sampleCallRhs;
	std::array<std::string, 4> rgbaTokens{
		"0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00"
	};
	std::array<size_t, 4> extractLineIdx{ SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX };
};

struct CbufExtractGroup {
	size_t loadLineIdx = 0;
	std::string loadSsa;
	std::array<std::string, 4> compSsa{};
	std::array<size_t, 4> compLineIdx{ SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX };
};

struct AlbedoLoadInputMeta {
	size_t lineIdx = 0;
	size_t blockId = 0;
	uint32_t sigId = 0;
	uint32_t col = 0;
};

struct AlbedoCbExtractMeta {
	std::string cbLoadSsa;
	std::string cbHandle;
	uint32_t cbRow = 0;
	uint32_t comp = 0;
	size_t cbHandleLineIdx = 0;
};

struct ParsedInlineSpecCacheKey {
	std::wstring lowerPath;
	uint64_t fileSize = 0;
	uint64_t lastWriteTicks = 0;

	auto operator<=>(const ParsedInlineSpecCacheKey &) const = default;
};

struct CachedInlineStageFileStamp {
	std::wstring fullPath;
	uint64_t fileSize = 0;
	uint64_t lastWriteTicks = 0;
};

struct CachedParsedInlineSpec {
	DX12ParsedPsEpilogue parsed;
	std::vector<CachedInlineStageFileStamp> stageStamps;
	uint64_t blobsHash = 0;
};

constexpr size_t kMaxPsEpilogueCacheEntries = 512;
constexpr size_t kMaxParsedInlineSpecCacheEntries = 64;
std::mutex gPsEpilogueCacheMutex;
std::map<EpilogueCacheKey, std::vector<uint8_t>> gPsEpilogueCache;
std::map<ParsedInlineSpecCacheKey, CachedParsedInlineSpec> gParsedInlineSpecCache;

uint64_t Fnv1a64(std::span<const uint8_t> bytes) noexcept
{
	uint64_t h = 14695981039346656037ull;
	for (uint8_t b : bytes) {
		h ^= static_cast<uint64_t>(b);
		h *= 1099511628211ull;
	}
	return h;
}

std::string_view TrimAscii(std::string_view s) noexcept
{
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
		s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
		s.remove_suffix(1);
	return s;
}

std::string FormatLlvmFloatExact(float v)
{
	const double d = static_cast<double>(v);
	uint64_t bits = 0;
	std::memcpy(&bits, &d, sizeof(bits));
	char buf[32];
	std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
	return std::string(buf);
}

bool ParseFloatToken(std::string_view s, float &out) noexcept
{
	s = TrimAscii(s);
	if (s.empty() || s.size() > 63)
		return false;
	char buf[64];
	std::memcpy(buf, s.data(), s.size());
	buf[s.size()] = '\0';
	char *end = nullptr;
	const float val = std::strtof(buf, &end);
	if (end == buf || *end != '\0' || !std::isfinite(val))
		return false;
	out = val;
	return true;
}

bool TryParseBinaryFloatOp(std::string_view rhs, std::string_view opPrefix,
	std::string &outOpA, std::string &outOpB)
{
	if (!rhs.starts_with(opPrefix))
		return false;
	const size_t floatPos = rhs.find("float ");
	if (floatPos == std::string_view::npos)
		return false;
	std::string_view ops = TrimAscii(rhs.substr(floatPos + 6));
	const size_t semi = ops.find(';');
	if (semi != std::string_view::npos)
		ops = TrimAscii(ops.substr(0, semi));
	const size_t comma = ops.find(',');
	if (comma == std::string_view::npos)
		return false;
	std::string_view a = TrimAscii(ops.substr(0, comma));
	std::string_view rest = TrimAscii(ops.substr(comma + 1));
	const size_t metaC = rest.find(',');
	std::string_view b = metaC == std::string_view::npos ? rest : TrimAscii(rest.substr(0, metaC));
	if (a.empty() || b.empty())
		return false;
	outOpA = std::string(a);
	outOpB = std::string(b);
	return true;
}

bool ReplaceSampleSrvHandle(std::string_view sampleCallRhs, std::string_view oldSrvHandle,
	std::string_view newSrvHandle, std::string &outCall)
{
	const std::string needle = "%dx.types.Handle " + std::string(oldSrvHandle) + ",";
	const size_t pos = sampleCallRhs.find(needle);
	if (pos == std::string_view::npos)
		return false;
	outCall.assign(sampleCallRhs);
	const std::string repl = "%dx.types.Handle " + std::string(newSrvHandle) + ",";
	outCall.replace(pos, needle.size(), repl);
	return true;
}

bool ParseUint32Token(std::string_view s, uint32_t &out) noexcept
{
	s = TrimAscii(s);
	if (s.empty())
		return false;
	uint64_t v = 0;
	for (char c : s) {
		if (c < '0' || c > '9')
			return false;
		v = v * 10u + static_cast<uint64_t>(c - '0');
		if (v > UINT32_MAX)
			return false;
	}
	out = static_cast<uint32_t>(v);
	return true;
}

void ReplaceAllInPlace(std::string &s, std::string_view from, std::string_view to)
{
	if (from.empty())
		return;
	size_t pos = 0;
	while ((pos = s.find(from, pos)) != std::string::npos) {
		s.replace(pos, from.size(), to);
		pos += to.size();
	}
}

bool IsValidFcmpPred(std::string_view op) noexcept
{
	return op == "ogt" || op == "oge" || op == "olt" || op == "ole" || op == "oeq" || op == "one";
}

bool TryFormatLlvmFloatLiteral(std::string_view raw, std::string &out)
{
	const std::string_view s = TrimAscii(raw);
	if (s.empty())
		return false;

	// Accept explicit 64-bit IEEE-754 hex float literals (LLVM format: 0x<16 hex digits>).
	if (s.starts_with("0x") || s.starts_with("0X")) {
		const std::string_view digits = s.substr(2);
		if (digits.empty() || digits.size() > 16)
			return false;
		uint64_t bits = 0;
		for (char c : digits) {
			bits <<= 4;
			if (c >= '0' && c <= '9')
				bits |= static_cast<uint64_t>(c - '0');
			else if (c >= 'a' && c <= 'f')
				bits |= static_cast<uint64_t>(10 + c - 'a');
			else if (c >= 'A' && c <= 'F')
				bits |= static_cast<uint64_t>(10 + c - 'A');
			else
				return false;
		}
		const double asDouble = std::bit_cast<double>(bits);
		if (!std::isfinite(asDouble))
			return false;
		const float asFloat = static_cast<float>(asDouble);
		if (!std::isfinite(asFloat) || static_cast<double>(asFloat) != asDouble)
			return false;
		char hexBuf[24]{};
		std::snprintf(hexBuf, sizeof(hexBuf), "0x%016llX", static_cast<unsigned long long>(bits));
		out = hexBuf;
		return true;
	}

	// Parse finite decimal float and emit canonical 64-bit IEEE-754 double hex of the
	// rounded float32 value so LLVM 3.7 (DXIL assembler) accepts any decimal such as 0.1 or 0.3.
	std::string tmp(s);
	errno = 0;
	char *endPtr = nullptr;
	const float parsed = std::strtof(tmp.c_str(), &endPtr);
	if (endPtr != tmp.c_str() + tmp.size() || !std::isfinite(parsed) || (errno == ERANGE && parsed != 0.0f))
		return false;
	const double widened = static_cast<double>(parsed);
	const uint64_t bits = std::bit_cast<uint64_t>(widened);
	char hexBuf[24]{};
	std::snprintf(hexBuf, sizeof(hexBuf), "0x%016llX", static_cast<unsigned long long>(bits));
	out = hexBuf;
	return true;
}

bool ParseKeyValueDirectiveMap(std::string_view val, std::unordered_map<std::string, std::string> &outKv)
{
	outKv.clear();
	while (!val.empty()) {
		const size_t comma = val.find(',');
		std::string_view item = TrimAscii(val.substr(0, comma));
		val.remove_prefix(comma == std::string_view::npos ? val.size() : comma + 1);
		if (item.empty())
			continue;
		const size_t eq = item.find('=');
		if (eq == std::string_view::npos)
			return false;
		std::string k(TrimAscii(item.substr(0, eq)));
		std::string v(TrimAscii(item.substr(eq + 1)));
		if (k.empty() || v.empty())
			return false;
		outKv[std::move(k)] = std::move(v);
	}
	return !outKv.empty();
}

bool IsSsaIdentChar(char c) noexcept
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
}

bool LineContainsExactSsaToken(std::string_view line, std::string_view token) noexcept
{
	if (token.empty())
		return false;
	const size_t semi = line.find(';');
	if (semi != std::string_view::npos)
		line = line.substr(0, semi);
	size_t pos = 0;
	while ((pos = line.find(token, pos)) != std::string_view::npos) {
		const size_t after = pos + token.size();
		if (after >= line.size() || !IsSsaIdentChar(line[after]))
			return true;
		pos = after;
	}
	return false;
}

std::string ExtractLineIndent(std::string_view raw)
{
	size_t i = 0;
	while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t'))
		++i;
	return i > 0 ? std::string(raw.substr(0, i)) : std::string("  ");
}

bool TryParseBlockLabelHeader(std::string_view rawLine, std::string &outLabel)
{
	const std::string_view trimmed = TrimAscii(rawLine);
	if (trimmed.empty())
		return false;
	// DXC disassembly format 1: "; <label>:79    ; preds = ..."
	static constexpr std::string_view kCommentLabel = "; <label>:";
	if (trimmed.starts_with(kCommentLabel)) {
		std::string_view rest = trimmed.substr(kCommentLabel.size());
		size_t len = 0;
		while (len < rest.size() && IsSsaIdentChar(rest[len]))
			++len;
		if (len > 0) {
			outLabel = std::string(rest.substr(0, len));
			return true;
		}
	}
	if (trimmed.front() == ';')
		return false;
	// Format 2: "labelName:   ; preds = ..."
	const size_t colon = trimmed.find(':');
	if (colon != std::string_view::npos && colon > 0) {
		const std::string_view head = trimmed.substr(0, colon);
		if (head.find(' ') == std::string_view::npos && head.find('=') == std::string_view::npos) {
			outLabel = std::string(head);
			return true;
		}
	}
	return false;
}

void CollectBranchTargets(std::string_view trimmed, std::vector<std::string> &outTargets)
{
	const size_t semi = trimmed.find(';');
	if (semi != std::string_view::npos)
		trimmed = TrimAscii(trimmed.substr(0, semi));
	if (!trimmed.starts_with("br ") && !trimmed.starts_with("switch "))
		return;
	static constexpr std::string_view kLabelKw = "label %";
	size_t pos = 0;
	while ((pos = trimmed.find(kLabelKw, pos)) != std::string_view::npos) {
		pos += kLabelKw.size();
		size_t len = 0;
		while (pos + len < trimmed.size() && IsSsaIdentChar(trimmed[pos + len]))
			++len;
		if (len > 0)
			outTargets.emplace_back(trimmed.substr(pos, len));
		pos += len;
	}
}

bool BlockDominates(
	const std::vector<std::vector<size_t>> &succs,
	size_t domBlock, size_t targetBlock)
{
	if (domBlock == targetBlock || domBlock == 0)
		return true;
	if (succs.empty() || domBlock >= succs.size() || targetBlock >= succs.size())
		return false;
	std::vector<uint8_t> visited(succs.size(), 0);
	std::queue<size_t> q;
	visited[0] = 1;
	q.push(0);
	while (!q.empty()) {
		const size_t u = q.front();
		q.pop();
		if (u == targetBlock)
			return false; // reachable from entry without traversing domBlock
		for (size_t v : succs[u]) {
			if (v < succs.size() && v != domBlock && !visited[v]) {
				visited[v] = 1;
				q.push(v);
			}
		}
	}
	return true;
}

bool TryParseSsaAssignment(std::string_view trimmed, std::string_view &outLhs, std::string_view &outRhs) noexcept
{
	const size_t semi = trimmed.find(';');
	if (semi != std::string_view::npos)
		trimmed = TrimAscii(trimmed.substr(0, semi));
	if (!trimmed.starts_with('%'))
		return false;
	const size_t eq = trimmed.find('=');
	if (eq == std::string_view::npos)
		return false;
	outLhs = TrimAscii(trimmed.substr(0, eq));
	outRhs = TrimAscii(trimmed.substr(eq + 1));
	return !outLhs.empty() && !outRhs.empty();
}

bool TryMatchSrvCreateHandleSlot(std::string_view rhs, uint32_t &outSlot) noexcept
{
	// SM 6.0..6.5: call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 <rangeId>, i32 <regIndex>, i1 ...)
	static constexpr std::string_view kCh = "call %dx.types.Handle @dx.op.createHandle(";
	if (rhs.starts_with(kCh)) {
		std::string_view args = rhs.substr(kCh.size());
		const size_t close = args.find(')');
		if (close == std::string_view::npos)
			return false;
		args = args.substr(0, close);
		std::array<std::string_view, 5> parts{};
		for (size_t i = 0; i < 5; ++i) {
			const size_t c = args.find(',');
			if (i < 4) {
				if (c == std::string_view::npos)
					return false;
				parts[i] = TrimAscii(args.substr(0, c));
				args.remove_prefix(c + 1);
			} else {
				parts[i] = TrimAscii(args);
			}
		}
		if (parts[0] != "i32 57" || parts[1] != "i8 0" || !parts[3].starts_with("i32 "))
			return false;
		return ParseUint32Token(parts[3].substr(4), outSlot);
	}

	// SM 6.6+: call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 <lo>, i32 <hi>, i32 0, i8 0 }, i32 <regIndex>, i1 ...)
	static constexpr std::string_view kChBind = "call %dx.types.Handle @dx.op.createHandleFromBinding(";
	if (rhs.starts_with(kChBind)) {
		const size_t lb = rhs.find('{');
		const size_t rb = rhs.find('}', lb == std::string_view::npos ? 0 : lb);
		if (lb == std::string_view::npos || rb == std::string_view::npos)
			return false;
		std::string_view bindBody = TrimAscii(rhs.substr(lb + 1, rb - lb - 1));
		// Expect 4 fields ending in ", i32 0, i8 0" (space 0, SRV class 0)
		std::array<std::string_view, 4> bParts{};
		for (size_t i = 0; i < 4; ++i) {
			const size_t c = bindBody.find(',');
			if (i < 3) {
				if (c == std::string_view::npos)
					return false;
				bParts[i] = TrimAscii(bindBody.substr(0, c));
				bindBody.remove_prefix(c + 1);
			} else {
				bParts[i] = TrimAscii(bindBody);
			}
		}
		if (bParts[2] != "i32 0" || bParts[3] != "i8 0")
			return false;
		std::string_view tail = TrimAscii(rhs.substr(rb + 1));
		if (!tail.starts_with(','))
			return false;
		tail = TrimAscii(tail.substr(1));
		const size_t c = tail.find(',');
		if (c == std::string_view::npos)
			return false;
		const std::string_view idxField = TrimAscii(tail.substr(0, c));
		if (!idxField.starts_with("i32 "))
			return false;
		return ParseUint32Token(idxField.substr(4), outSlot);
	}
	return false;
}

bool TryMatchAnnotateHandleSource(std::string_view rhs, std::string &outRawHandle)
{
	static constexpr std::string_view kAnn = "call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ";
	if (!rhs.starts_with(kAnn))
		return false;
	std::string_view rest = rhs.substr(kAnn.size());
	const size_t c = rest.find(',');
	if (c == std::string_view::npos)
		return false;
	outRawHandle = std::string(TrimAscii(rest.substr(0, c)));
	return !outRawHandle.empty();
}

bool IsSampleCallOnHandle(std::string_view rhs, std::string_view srvHandle) noexcept
{
	if (!rhs.starts_with("call %dx.types.ResRet.f32 @dx.op.sample"))
		return false;
	const size_t lp = rhs.find('(');
	if (lp == std::string_view::npos)
		return false;
	std::string_view args = rhs.substr(lp + 1);
	const size_t c0 = args.find(',');
	if (c0 == std::string_view::npos)
		return false;
	args = TrimAscii(args.substr(c0 + 1));
	static constexpr std::string_view kHandleTy = "%dx.types.Handle ";
	if (!args.starts_with(kHandleTy))
		return false;
	args = args.substr(kHandleTy.size());
	const size_t c1 = args.find(',');
	if (c1 == std::string_view::npos)
		return false;
	return TrimAscii(args.substr(0, c1)) == srvHandle;
}

bool TryMatchExtractValueIndex(
	std::string_view rhs, std::string_view structTypePrefix,
	std::string &outSrcSsa, uint32_t &outCompIdx)
{
	if (!rhs.starts_with(structTypePrefix))
		return false;
	std::string_view rest = TrimAscii(rhs.substr(structTypePrefix.size()));
	const size_t c = rest.find(',');
	if (c == std::string_view::npos)
		return false;
	outSrcSsa = std::string(TrimAscii(rest.substr(0, c)));
	std::string_view idxPart = TrimAscii(rest.substr(c + 1));
	const size_t metaC = idxPart.find(',');
	if (metaC != std::string_view::npos)
		idxPart = TrimAscii(idxPart.substr(0, metaC));
	return !outSrcSsa.empty() && ParseUint32Token(idxPart, outCompIdx);
}

bool TryParseFmulLine(std::string_view line, FmulBinaryDef &out)
{
	const std::string_view trimmed = TrimAscii(line);
	if (!trimmed.starts_with('%'))
		return false;
	const size_t eq = trimmed.find('=');
	if (eq == std::string_view::npos)
		return false;
	const std::string_view lhs = TrimAscii(trimmed.substr(0, eq));
	std::string_view rhs = TrimAscii(trimmed.substr(eq + 1));
	if (!rhs.starts_with("fmul ") && !rhs.starts_with("fmul\t"))
		return false;
	const size_t floatPos = rhs.find("float ");
	if (floatPos == std::string_view::npos)
		return false;
	std::string_view ops = TrimAscii(rhs.substr(floatPos + 6));
	const size_t semi = ops.find(';');
	if (semi != std::string_view::npos)
		ops = TrimAscii(ops.substr(0, semi));
	const size_t comma = ops.find(',');
	if (comma == std::string_view::npos)
		return false;
	std::string_view opA = TrimAscii(ops.substr(0, comma));
	std::string_view rest = TrimAscii(ops.substr(comma + 1));
	// Strip trailing metadata attachment such as ", !dbg !123"
	const size_t metaComma = rest.find(',');
	std::string_view opB = metaComma == std::string_view::npos ? rest : TrimAscii(rest.substr(0, metaComma));
	if (lhs.empty() || opA.empty() || opB.empty())
		return false;
	out.lhs = std::string(lhs);
	out.opA = std::string(opA);
	out.opB = std::string(opB);
	return true;
}

bool TryParseBinaryFloatOpLine(std::string_view line, std::string_view opName,
	std::string &outLhs, std::string &outOpA, std::string &outOpB)
{
	const std::string_view trimmed = TrimAscii(line);
	if (!trimmed.starts_with('%'))
		return false;
	const size_t eq = trimmed.find('=');
	if (eq == std::string_view::npos)
		return false;
	const std::string_view lhs = TrimAscii(trimmed.substr(0, eq));
	std::string_view rhs = TrimAscii(trimmed.substr(eq + 1));
	if (!rhs.starts_with(opName) || rhs.size() <= opName.size() ||
		(rhs[opName.size()] != ' ' && rhs[opName.size()] != '\t'))
		return false;
	const size_t floatPos = rhs.find("float ");
	if (floatPos == std::string_view::npos)
		return false;
	std::string_view ops = TrimAscii(rhs.substr(floatPos + 6));
	const size_t semi = ops.find(';');
	if (semi != std::string_view::npos)
		ops = TrimAscii(ops.substr(0, semi));
	const size_t comma = ops.find(',');
	if (comma == std::string_view::npos)
		return false;
	std::string_view opA = TrimAscii(ops.substr(0, comma));
	std::string_view rest = TrimAscii(ops.substr(comma + 1));
	const size_t metaComma = rest.find(',');
	std::string_view opB = metaComma == std::string_view::npos ? rest : TrimAscii(rest.substr(0, metaComma));
	if (lhs.empty() || opA.empty() || opB.empty())
		return false;
	outLhs = std::string(lhs);
	outOpA = std::string(opA);
	outOpB = std::string(opB);
	return true;
}

bool TryParseSsaDefName(std::string_view line, std::string &outDef)
{
	const std::string_view trimmed = TrimAscii(line);
	if (!trimmed.starts_with('%'))
		return false;
	const size_t eq = trimmed.find('=');
	if (eq == std::string_view::npos)
		return false;
	const std::string_view lhs = TrimAscii(trimmed.substr(0, eq));
	if (lhs.empty() || lhs[0] != '%')
		return false;
	outDef = std::string(lhs);
	return true;
}

bool LineUsesSsaToken(std::string_view line, std::string_view token)
{
	if (token.empty())
		return false;
	const size_t semi = line.find(';');
	const size_t eq = line.find('=');
	size_t searchStart = (eq != std::string_view::npos && (semi == std::string_view::npos || eq < semi)) ? (eq + 1) : 0;
	const size_t limit = (semi == std::string_view::npos) ? line.size() : semi;
	size_t pos = searchStart;
	while (pos < limit && (pos = line.find(token, pos)) != std::string_view::npos && pos < limit) {
		const size_t after = pos + token.size();
		const bool beforeOk = (pos == searchStart) || !IsSsaIdentChar(line[pos - 1]);
		const bool afterOk = (after >= limit) || !IsSsaIdentChar(line[after]);
		if (beforeOk && afterOk)
			return true;
		pos = after;
	}
	return false;
}

bool TryParseStoreOutputF32Line(std::string_view rawLine, size_t lineStart, size_t lineEnd, StoreOutputLine &out)
{
	static constexpr std::string_view kCall = "call void @dx.op.storeOutput.f32(";
	const size_t callPos = rawLine.find(kCall);
	if (callPos == std::string_view::npos)
		return false;
	// Ensure not commented out before callPos
	for (size_t i = 0; i < callPos; ++i) {
		if (rawLine[i] != ' ' && rawLine[i] != '\t')
			return false;
	}
	const size_t argsStart = callPos + kCall.size();
	const size_t closeParen = rawLine.find(')', argsStart);
	if (closeParen == std::string_view::npos)
		return false;

	std::string_view args = rawLine.substr(argsStart, closeParen - argsStart);
	std::array<std::string_view, 5> parts{};
	for (size_t k = 0; k < 5; ++k) {
		const size_t c = args.find(',');
		if (k < 4) {
			if (c == std::string_view::npos)
				return false;
			parts[k] = TrimAscii(args.substr(0, c));
			args.remove_prefix(c + 1);
		} else {
			if (c != std::string_view::npos)
				return false;
			parts[k] = TrimAscii(args);
		}
	}

	if (!parts[0].starts_with("i32 ") || !parts[1].starts_with("i32 ") ||
		!parts[2].starts_with("i32 ") || !parts[3].starts_with("i8 ") ||
		!parts[4].starts_with("float "))
		return false;

	uint32_t opcode = 0, sigId = 0, row = 0, col = 0;
	if (!ParseUint32Token(parts[0].substr(4), opcode) || opcode != 5u ||
		!ParseUint32Token(parts[1].substr(4), sigId) ||
		!ParseUint32Token(parts[2].substr(4), row) ||
		!ParseUint32Token(parts[3].substr(3), col) || col > 3u)
		return false;

	const std::string_view valTok = TrimAscii(parts[4].substr(6));
	if (valTok.empty())
		return false;

	out.lineStart = lineStart;
	out.lineEnd = lineEnd;
	out.sigId = sigId;
	out.row = row;
	out.col = static_cast<uint8_t>(col);
	out.valueToken = std::string(valTok);
	out.indent = std::string(rawLine.substr(0, callPos));
	return true;
}

bool TryUnpremultiplyRgbTriplet(
	const std::unordered_map<std::string, FmulBinaryDef> &fmulDefs,
	const std::string &rTok, const std::string &gTok, const std::string &bTok,
	std::string &outUnpremulR, std::string &outUnpremulG, std::string &outUnpremulB,
	std::string &outCommonFactor)
{
	const auto itR = fmulDefs.find(rTok);
	const auto itG = fmulDefs.find(gTok);
	const auto itB = fmulDefs.find(bTok);
	if (itR == fmulDefs.end() || itG == fmulDefs.end() || itB == fmulDefs.end())
		return false;

	const auto matchOther = [](const FmulBinaryDef &def, const std::string &factor, std::string &other) -> bool {
		if (def.opB == factor) {
			other = def.opA;
			return true;
		}
		if (def.opA == factor) {
			other = def.opB;
			return true;
		}
		return false;
	};

	const std::array<std::string, 2> candidates{ itR->second.opB, itR->second.opA };
	for (const std::string &cand : candidates) {
		if (cand.empty())
			continue;
		std::string uR, uG, uB;
		if (matchOther(itR->second, cand, uR) &&
			matchOther(itG->second, cand, uG) &&
			matchOther(itB->second, cand, uB)) {
			// Reject degenerate constant 1.0 factor or identical triple where factor is actually the color
			if (cand == "1.000000e+00" || cand == "0.000000e+00")
				continue;
			outUnpremulR = std::move(uR);
			outUnpremulG = std::move(uG);
			outUnpremulB = std::move(uB);
			outCommonFactor = cand;
			return true;
		}
	}
	return false;
}

bool IsBasicBlockBoundaryLine(std::string_view trimmed) noexcept
{
	if (trimmed.empty() || trimmed.front() == ';')
		return false;
	if (trimmed == "}" || trimmed.starts_with("ret ") || trimmed == "ret void" ||
		trimmed.starts_with("br ") || trimmed.starts_with("switch ") || trimmed == "unreachable")
		return true;
	// LLVM basic block label like "12:" or "endif.3:"
	const size_t colon = trimmed.find(':');
	if (colon != std::string_view::npos && colon > 0) {
		const std::string_view head = trimmed.substr(0, colon);
		if (head.find(' ') == std::string_view::npos && head.find('=') == std::string_view::npos)
			return true;
	}
	return false;
}

std::string ExpandEpilogueToken(
	std::string_view templ, size_t blockIdx,
	std::string_view inR, std::string_view inG, std::string_view inB, std::string_view inA,
	std::string_view iniHandleName,
	const std::unordered_map<uint32_t, std::array<std::string, 4>> &texTokensBySlot)
{
	std::string s(templ);
	const std::string blockPrefix = "%pb_ep_b" + std::to_string(blockIdx) + "_";
	ReplaceAllInPlace(s, "%pb_ep_", blockPrefix);
	// Entry-level aux SRV handles (%pb_ep_auxh_<k>) are hoisted once at function entry.
	ReplaceAllInPlace(s, blockPrefix + "auxh_", "%pb_ep_auxh_");
	ReplaceAllInPlace(s, "${in_r}", inR);
	ReplaceAllInPlace(s, "${in_g}", inG);
	ReplaceAllInPlace(s, "${in_b}", inB);
	ReplaceAllInPlace(s, "${in_a}", inA);
	ReplaceAllInPlace(s, "${iniparams_handle}", iniHandleName);
	for (const auto &[slot, rgba] : texTokensBySlot) {
		const std::string pfx = "${tex" + std::to_string(slot) + "_";
		ReplaceAllInPlace(s, pfx + "r}", rgba[0]);
		ReplaceAllInPlace(s, pfx + "g}", rgba[1]);
		ReplaceAllInPlace(s, pfx + "b}", rgba[2]);
		ReplaceAllInPlace(s, pfx + "a}", rgba[3]);
	}
	return s;
}

// Lowers PB_DXIL_EPILOGUE_V1 BufferLoad(IniParams) instructions to Root CBV (b0, space120)
// CBufferLoadLegacy instructions so runtime binding uses SetGraphicsRootConstantBufferView
// with zero descriptor heap copying (safe on 1,000,000-descriptor bindless heaps).
std::vector<std::string> LowerEpilogueBodyIniParamsToRootCbv(const std::vector<std::string> &bodyLines)
{
	static constexpr std::string_view kBufLoadPrefix =
		"call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle ${iniparams_handle},";
	static constexpr std::string_view kExtractPrefix =
		"extractvalue %dx.types.ResRet.f32 ";

	std::vector<std::string> out;
	out.reserve(bodyLines.size());
	std::unordered_set<std::string> loweredVals;

	for (const std::string &rawLine : bodyLines) {
		const std::string_view line = TrimAscii(rawLine);
		const size_t eq = line.find('=');
		if (eq != std::string_view::npos) {
			const std::string_view lhs = TrimAscii(line.substr(0, eq));
			const std::string_view rhs = TrimAscii(line.substr(eq + 1));
			if (rhs.starts_with(kBufLoadPrefix)) {
				std::string_view rest = TrimAscii(rhs.substr(kBufLoadPrefix.size()));
				const size_t comma = rest.find(',');
				if (comma != std::string_view::npos) {
					const std::string_view idxArg = TrimAscii(rest.substr(0, comma));
					loweredVals.emplace(lhs);
					std::string rewritten(lhs);
					rewritten.append(" = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ${iniparams_handle}, ")
						.append(idxArg)
						.push_back(')');
					out.push_back(std::move(rewritten));
					continue;
				}
			} else if (rhs.starts_with(kExtractPrefix)) {
				std::string_view rest = TrimAscii(rhs.substr(kExtractPrefix.size()));
				const size_t comma = rest.find(',');
				if (comma != std::string_view::npos) {
					const std::string_view valTok = TrimAscii(rest.substr(0, comma));
					if (loweredVals.contains(std::string(valTok))) {
						std::string rewritten(lhs);
						rewritten.append(" = extractvalue %dx.types.CBufRet.f32 ").append(rest);
						out.push_back(std::move(rewritten));
						continue;
					}
				}
			}
		}
		out.push_back(rawLine);
	}
	return out;
}

} // namespace

bool DX12ParseDxilPsEpilogue(std::string_view text, DX12ParsedPsEpilogue &out, std::string &diagnostics)
{
	out = {};
	if (text.size() >= 3 &&
		static_cast<uint8_t>(text[0]) == 0xEF &&
		static_cast<uint8_t>(text[1]) == 0xBB &&
		static_cast<uint8_t>(text[2]) == 0xBF) {
		text.remove_prefix(3);
	}

	bool sawMagic = false;
	bool sawInlineV2 = false;
	bool inBody = false;
	while (!text.empty()) {
		const size_t nl = text.find('\n');
		std::string_view line = TrimAscii(text.substr(0, nl));
		text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);

		if (line.empty())
			continue;
		if (!inBody && line.starts_with(';')) {
			if (line.find("PB_DXIL_EPILOGUE_V1") != std::string_view::npos)
				sawMagic = true;
			if (line.find("PB_DXIL_INLINE_V2") != std::string_view::npos) {
				sawMagic = true;
				sawInlineV2 = true;
			}
			continue;
		}
		if (!inBody && (line == "[Body]" || line == "[body]")) {
			inBody = true;
			continue;
		}
		if (!inBody) {
			const size_t eq = line.find('=');
			if (eq == std::string_view::npos)
				continue;
			const std::string_view key = TrimAscii(line.substr(0, eq));
			const std::string_view val = TrimAscii(line.substr(eq + 1));
			if (key == "uses_iniparams_buffer") {
				out.usesIniParamsBuffer = (val == "1" || val == "true");
			} else if (key == "aux_srv_count") {
				uint32_t cnt = 0;
				if (!ParseUint32Token(val, cnt) || cnt > kPbMaxAuxSrvCount) {
					diagnostics = "invalid aux_srv_count in ps_epilogue";
					return false;
				}
				out.auxSrvCount = (std::max)(out.auxSrvCount, cnt);
			} else if (key == "carry_float4_count") {
				uint32_t cnt = 0;
				if (!ParseUint32Token(val, cnt) || cnt > 3u) {
					diagnostics = "invalid carry_float4_count in ps_epilogue";
					return false;
				}
				out.carryFloat4Count = cnt;
			} else if (key == "stage" && sawInlineV2) {
				const size_t c0 = val.find(',');
				const std::string_view kindStr = TrimAscii(val.substr(0, c0));
				DX12DxilInlineStageSpec stage{};
				if (kindStr == "toon_albedo") stage.kind = DX12DxilInlineStageKind::ToonAlbedo;
				else if (kindStr == "toon_cel_shade") stage.kind = DX12DxilInlineStageKind::ToonCelShade;
				else if (kindStr == "toon_paint") stage.kind = DX12DxilInlineStageKind::ToonPaint;
				else if (kindStr == "toon_rim") stage.kind = DX12DxilInlineStageKind::ToonRim;
				else if (kindStr == "toon_mrt_o2w") stage.kind = DX12DxilInlineStageKind::ToonMrtO2W;
				else if (kindStr == "outline_main") stage.kind = DX12DxilInlineStageKind::OutlineMain;
				else {
					diagnostics = "unknown stage kind in PB_DXIL_INLINE_V2: " + std::string(kindStr);
					return false;
				}
				std::unordered_map<std::string, std::string> kv;
				if (c0 == std::string_view::npos || !ParseKeyValueDirectiveMap(val.substr(c0 + 1), kv) ||
					!kv.contains("blob") || kv["blob"].empty()) {
					diagnostics = "malformed stage directive in PB_DXIL_INLINE_V2";
					return false;
				}
				stage.blobRelPath = kv["blob"];
				if (const auto optIt = kv.find("optional"); optIt != kv.end())
					stage.optional = (optIt->second == "1" || optIt->second == "true");
				out.inlineStages.push_back(std::move(stage));
			} else if (key == "albedo_ndv_basis") {
				std::unordered_map<std::string, std::string> kv;
				DX12PsEpilogueAlbedoNdvBasis basis{};
				basis.enabled = true;
				if (!ParseKeyValueDirectiveMap(val, kv)) {
					diagnostics = "malformed albedo_ndv_basis directive in ps_epilogue";
					return false;
				}
				if (kv.contains("slot") && !ParseUint32Token(kv["slot"], basis.texSlot)) {
					diagnostics = "invalid slot in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("n0") && !ParseFloatToken(kv["n0"], basis.n0)) {
					diagnostics = "invalid n0 in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("n1") && !ParseFloatToken(kv["n1"], basis.n1)) {
					diagnostics = "invalid n1 in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("n2") && !ParseFloatToken(kv["n2"], basis.n2)) {
					diagnostics = "invalid n2 in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("aux_graze") && !ParseUint32Token(kv["aux_graze"], basis.auxGrazeSlot)) {
					diagnostics = "invalid aux_graze in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("aux_face") && !ParseUint32Token(kv["aux_face"], basis.auxFaceSlot)) {
					diagnostics = "invalid aux_face in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("cel_base")) {
					if (!ParseFloatToken(kv["cel_base"], basis.celBase)) {
						diagnostics = "invalid cel_base in albedo_ndv_basis";
						return false;
					}
					basis.celSoften = true;
				}
				if (kv.contains("cel_ndl")) {
					if (!ParseFloatToken(kv["cel_ndl"], basis.celNdl)) {
						diagnostics = "invalid cel_ndl in albedo_ndv_basis";
						return false;
					}
					basis.celSoften = true;
				}
				if (kv.contains("paint_blend")) {
					if (!ParseFloatToken(kv["paint_blend"], basis.paintBlendWeight) ||
						!(basis.paintBlendWeight >= 0.0f && basis.paintBlendWeight <= 1.0f)) {
						diagnostics = "invalid paint_blend in albedo_ndv_basis";
						return false;
					}
					basis.paintBlend = basis.paintBlendWeight > 0.0f;
				}
				if (kv.contains("paint_base") && !ParseFloatToken(kv["paint_base"], basis.paintBase)) {
					diagnostics = "invalid paint_base in albedo_ndv_basis";
					return false;
				}
				if (kv.contains("paint_ndl") && !ParseFloatToken(kv["paint_ndl"], basis.paintNdl)) {
					diagnostics = "invalid paint_ndl in albedo_ndv_basis";
					return false;
				}
				if (!(basis.n0 > 0.0f && basis.n0 < basis.n1 && basis.n1 < basis.n2 && basis.n2 <= 1.0f) ||
					basis.auxGrazeSlot >= kPbMaxAuxSrvCount || basis.auxFaceSlot >= kPbMaxAuxSrvCount ||
					basis.auxGrazeSlot == basis.auxFaceSlot) {
					diagnostics = "invalid node range or aux slots in albedo_ndv_basis";
					return false;
				}
				const uint32_t reqAux = (std::max)(basis.auxGrazeSlot, basis.auxFaceSlot) + 1u;
				out.auxSrvCount = (std::max)(out.auxSrvCount, reqAux);
				out.albedoNdvBasis = basis;
			} else if (key == "space") {
				out.space = (val == "direct") ?
					DX12PsEpilogueColorSpace::Direct : DX12PsEpilogueColorSpace::AutoUnpremultiply;
			} else if (key == "tex_sample_slot") {
				uint32_t slot = 0;
				if (ParseUint32Token(val, slot))
					out.texSampleSlots.push_back(slot);
			} else if (key == "tex_uv_st_override") {
				std::unordered_map<std::string, std::string> kv;
				DX12PsEpilogueTexUvStOverride uv{};
				if (!ParseKeyValueDirectiveMap(val, kv) ||
					!ParseUint32Token(kv["slot"], uv.texSlot) ||
					!ParseUint32Token(kv["cond_slot"], uv.condSlot) ||
					uv.condSlot >= kPbIniParamsRootCbvFloat4Count ||
					!ParseUint32Token(kv["cond_comp"], uv.condComp) || uv.condComp > 3u ||
					!ParseUint32Token(kv["uv_slot"], uv.uvSlot) ||
					uv.uvSlot >= kPbIniParamsRootCbvFloat4Count ||
					!IsValidFcmpPred(kv["cond_op"]) ||
					!TryFormatLlvmFloatLiteral(kv["cond_val"], uv.condVal)) {
					diagnostics = "malformed tex_uv_st_override directive in ps_epilogue";
					return false;
				}
				uv.condOp = kv["cond_op"];
				out.texUvStOverrides.push_back(std::move(uv));
				out.usesIniParamsBuffer = true;
			} else if (key == "tex_mask_override") {
				std::unordered_map<std::string, std::string> kv;
				DX12PsEpilogueTexMaskOverride mk{};
				if (!ParseKeyValueDirectiveMap(val, kv) ||
					!ParseUint32Token(kv["slot"], mk.texSlot) ||
					!ParseUint32Token(kv["cond_slot"], mk.condSlot) ||
					mk.condSlot >= kPbIniParamsRootCbvFloat4Count ||
					!ParseUint32Token(kv["cond_comp"], mk.condComp) || mk.condComp > 3u ||
					!ParseUint32Token(kv["src_comp"], mk.srcComp) || mk.srcComp > 3u ||
					!IsValidFcmpPred(kv["cond_op"]) ||
					!TryFormatLlvmFloatLiteral(kv["cond_val"], mk.condVal)) {
					diagnostics = "malformed tex_mask_override directive in ps_epilogue";
					return false;
				}
				mk.condOp = kv["cond_op"];
				out.texMaskOverrides.push_back(std::move(mk));
				out.usesIniParamsBuffer = true;
			} else if (key == "declare") {
				if (!val.empty())
					out.declares.emplace_back(val);
			} else if (key == "out_r") {
				if (!val.empty())
					out.outR = std::string(val);
			} else if (key == "out_g") {
				if (!val.empty())
					out.outG = std::string(val);
			} else if (key == "out_b") {
				if (!val.empty())
					out.outB = std::string(val);
			} else if (key == "out_a") {
				if (!val.empty())
					out.outA = std::string(val);
			}
		} else {
			if (line.starts_with(';'))
				continue;
			out.bodyLines.emplace_back(line);
		}
	}

	if (!sawMagic) {
		diagnostics = "missing PB_DXIL_EPILOGUE_V1 or PB_DXIL_INLINE_V2 header";
		return false;
	}
	if (sawInlineV2 && out.inlineStages.empty()) {
		diagnostics = "PB_DXIL_INLINE_V2 header has no stage directives";
		return false;
	}
	return true;
}

ComPtr<IDxcBlob> DX12ApplyDxilPsEpilogueFromSpec(
	std::span<const uint8_t> originalPsDxil, const DX12ParsedPsEpilogue &epilogue,
	int configuredIniParamsRegister, std::string &diagnostics)
{
	std::string model;
	if (originalPsDxil.empty() ||
		!dx12_shader_parse::GetDxilShaderModel(originalPsDxil.data(), originalPsDxil.size(), &model) ||
		!model.starts_with("ps_6_")) {
		diagnostics = "target shader is not an SM6 DXIL pixel shader";
		return {};
	}
	int dxilMinor = 0;
	if (model.size() > 5 && model[5] >= '0' && model[5] <= '9')
		dxilMinor = model[5] - '0';

	const auto disasmBlob = DX12DisassembleDxil(originalPsDxil);
	if (!disasmBlob || !disasmBlob->GetStringLength()) {
		diagnostics = "failed to disassemble target DXIL pixel shader";
		return {};
	}
	const std::string originalListing(disasmBlob->GetStringPointer(), disasmBlob->GetStringLength());
	std::string listing = originalListing;

	if (!epilogue.inlineStages.empty()) {
		bool inlineNeedsIni = false;
		uint32_t inlineAuxCount = 0u;
		std::vector<std::string> inlineDecls;
		if (!DX12ApplyDxilInlineV2ToListing(listing, dxilMinor, epilogue,
			inlineNeedsIni, inlineAuxCount, inlineDecls, diagnostics)) {
			return {};
		}
		if (inlineNeedsIni && configuredIniParamsRegister < 0) {
			diagnostics = "ps_epilogue inline stage requires IniParams, which is disabled (ini_params = -1)";
			return {};
		}
		if (!inlineDecls.empty()) {
			bool insertedResources = false;
			DX12InsertDxilDeclarations(listing, inlineDecls, dxilMinor, insertedResources);
		}
		if (inlineNeedsIni) {
			DX12InsertDxilIniParamsRootCbv(listing, dxilMinor);
		}
		if (inlineAuxCount > 0u) {
			DX12InsertDxilAuxSrvs(listing, dxilMinor, inlineAuxCount);
		}
		return DX12AssembleDxilReplacement(originalPsDxil, listing, diagnostics, originalListing, configuredIniParamsRegister);
	}
	const bool needsIniParams = epilogue.usesIniParamsBuffer ||
		!epilogue.texUvStOverrides.empty() || !epilogue.texMaskOverrides.empty();
	if (needsIniParams && configuredIniParamsRegister < 0) {
		diagnostics = "ps_epilogue requires IniParams, which is disabled (ini_params = -1)";
		return {};
	}
	const int iniReg = configuredIniParamsRegister;
	uint32_t auxSrvCount = epilogue.auxSrvCount;
	if (epilogue.albedoNdvBasis.enabled) {
		auxSrvCount = (std::max)(auxSrvCount,
			(std::max)(epilogue.albedoNdvBasis.auxGrazeSlot, epilogue.albedoNdvBasis.auxFaceSlot) + 1u);
	}
	const bool needsAuxSrvs = auxSrvCount > 0u;

	const std::vector<std::string> loweredBodyLines = needsIniParams ?
		LowerEpilogueBodyIniParamsToRootCbv(epilogue.bodyLines) : epilogue.bodyLines;
	const bool bodyStillCallsBufferLoad = std::any_of(loweredBodyLines.begin(), loweredBodyLines.end(),
		[](const std::string &l) { return l.find("@dx.op.bufferLoad.f32(") != std::string::npos; });

	std::vector<std::string> allDecls;
	allDecls.reserve(epilogue.declares.size() + 8);
	for (const std::string &decl : epilogue.declares) {
		if (needsIniParams && !bodyStillCallsBufferLoad &&
			decl.find("@dx.op.bufferLoad.f32(") != std::string::npos) {
			continue;
		}
		allDecls.push_back(decl);
	}
	if (needsIniParams || epilogue.albedoNdvBasis.enabled) {
		if (listing.find("%dx.types.CBufRet.f32 = type") == std::string::npos)
			allDecls.emplace_back("%dx.types.CBufRet.f32 = type { float, float, float, float }");
		if (listing.find("@dx.op.cbufferLoadLegacy.f32(") == std::string::npos)
			allDecls.emplace_back("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) nounwind readonly");
	}
	if (epilogue.albedoNdvBasis.enabled) {
		if (listing.find("@dx.op.unary.f32(") == std::string::npos)
			allDecls.emplace_back("declare float @dx.op.unary.f32(i32, float) nounwind readnone");
		if (listing.find("@dx.op.binary.f32(") == std::string::npos)
			allDecls.emplace_back("declare float @dx.op.binary.f32(i32, float, float) nounwind readnone");
		if (listing.find("@dx.op.dot3.f32(") == std::string::npos)
			allDecls.emplace_back("declare float @dx.op.dot3.f32(i32, float, float, float, float, float, float) nounwind readnone");
	}

	uint32_t iniParamsCbvRangeId = 0;
	if (needsIniParams) {
		if (!DX12PlanDxilIniParamsRootCbvRangeId(listing, iniParamsCbvRangeId)) {
			diagnostics = "target shader already binds CBV b0, space120; refusing to overwrite";
			return {};
		}
	}
	std::vector<uint32_t> auxSrvRangeIds;
	if (needsAuxSrvs) {
		if (!DX12PlanDxilAuxSrvRangeIds(listing, auxSrvCount, auxSrvRangeIds)) {
			diagnostics = "failed to plan Aux SRV range IDs for ps_epilogue";
			return {};
		}
	}

	// Locate function definition, build per-line & basic-block CFG representation, and collect fmul + storeOutput groups.
	std::unordered_map<std::string, FmulBinaryDef> fmulDefs;
	std::vector<std::pair<size_t, std::vector<StoreOutputLine>>> blockStoreGroups;
	std::vector<StoreOutputLine> currentBlockStores;
	std::vector<ParsedFnLine> fnLines;
	std::unordered_map<std::string, size_t> blockIdByLabel;
	std::vector<std::vector<std::string>> blockOutTargetLabels;
	size_t fnOpenLineEnd = SIZE_MAX;
	std::string fnEntryIndent = "  ";
	bool inFunction = false;
	bool parsedPrimaryFunction = false;
	size_t currentBlockId = 0;

	size_t cursor = 0;
	while (cursor < listing.size()) {
		const size_t nl = listing.find('\n', cursor);
		const size_t lineEnd = (nl == std::string::npos) ? listing.size() : (nl + 1);
		std::string_view rawLine(listing.data() + cursor, (nl == std::string::npos ? listing.size() : nl) - cursor);
		if (!rawLine.empty() && rawLine.back() == '\r')
			rawLine.remove_suffix(1);
		const std::string_view trimmed = TrimAscii(rawLine);

		if (!inFunction) {
			if (!parsedPrimaryFunction && trimmed.starts_with("define ") && trimmed.find('{') != std::string_view::npos) {
				inFunction = true;
				fnOpenLineEnd = lineEnd;
				fmulDefs.clear();
				currentBlockStores.clear();
				fnLines.clear();
				blockIdByLabel.clear();
				blockOutTargetLabels.assign(1, {});
				currentBlockId = 0;
				blockIdByLabel["0"] = 0;
				blockIdByLabel["entry"] = 0;
			}
		} else {
			std::string newLabel;
			if (TryParseBlockLabelHeader(rawLine, newLabel)) {
				if (!currentBlockStores.empty()) {
					blockStoreGroups.emplace_back(currentBlockId, std::move(currentBlockStores));
					currentBlockStores.clear();
				}
				currentBlockId = blockOutTargetLabels.size();
				blockOutTargetLabels.emplace_back();
				blockIdByLabel[newLabel] = currentBlockId;
			}

			if (trimmed == "}") {
				if (!currentBlockStores.empty()) {
					blockStoreGroups.emplace_back(currentBlockId, std::move(currentBlockStores));
					currentBlockStores.clear();
				}
				inFunction = false;
				if (!blockStoreGroups.empty())
					parsedPrimaryFunction = true;
			} else {
				if (fnLines.empty() && !trimmed.empty() && trimmed.front() != ';')
					fnEntryIndent = ExtractLineIndent(rawLine);

				fnLines.push_back(ParsedFnLine{
					cursor, lineEnd, currentBlockId, std::string(rawLine), ExtractLineIndent(rawLine)
				});

				CollectBranchTargets(trimmed, blockOutTargetLabels[currentBlockId]);

				FmulBinaryDef fmul{};
				if (TryParseFmulLine(rawLine, fmul))
					fmulDefs[fmul.lhs] = std::move(fmul);

				StoreOutputLine store{};
				if (TryParseStoreOutputF32Line(rawLine, cursor, lineEnd, store) && store.row == 0)
					currentBlockStores.push_back(std::move(store));

				if (IsBasicBlockBoundaryLine(trimmed) && !currentBlockStores.empty()) {
					blockStoreGroups.emplace_back(currentBlockId, std::move(currentBlockStores));
					currentBlockStores.clear();
				}
			}
		}
		cursor = lineEnd;
	}
	if (!currentBlockStores.empty())
		blockStoreGroups.emplace_back(currentBlockId, std::move(currentBlockStores));

	if (blockStoreGroups.empty() || fnOpenLineEnd == SIZE_MAX) {
		diagnostics = "no @dx.op.storeOutput.f32 instructions found in pixel shader";
		return {};
	}

	std::vector<std::vector<size_t>> cfgSuccs(blockOutTargetLabels.size());
	for (size_t b = 0; b < blockOutTargetLabels.size(); ++b) {
		for (const std::string &lbl : blockOutTargetLabels[b]) {
			const auto it = blockIdByLabel.find(lbl);
			if (it != blockIdByLabel.end())
				cfgSuccs[b].push_back(it->second);
		}
	}

	// Pick the primary color target sigId (first sigId that writes RGB columns 0, 1, 2 in row 0).
	std::optional<uint32_t> targetSigId;
	for (const auto &[blkId, grp] : blockStoreGroups) {
		std::map<uint32_t, uint8_t> maskBySig;
		for (const auto &s : grp)
			maskBySig[s.sigId] |= static_cast<uint8_t>(1u << s.col);
		for (const auto &[sig, mask] : maskBySig) {
			if ((mask & 0x7u) == 0x7u) {
				targetSigId = sig;
				break;
			}
		}
		if (targetSigId.has_value())
			break;
	}
	if (!targetSigId.has_value()) {
		diagnostics = "pixel shader does not write RGB channels (0..2) to a color output target";
		return {};
	}

	std::vector<PendingTextEdit> edits;
	int editSeq = 0;
	const std::string entryIniHandle = "%pb_ep_inih_entry";

	if (needsIniParams) {
		std::string entryHandleCode;
		if (dxilMinor >= 6) {
			const std::string rawH = "%pb_ep_inih_entry_raw";
			const std::string regStr = std::to_string(kPbIniParamsRootCbvReg);
			const std::string spaceStr = std::to_string(kPbIniParamsRootCbvSpace);
			entryHandleCode.append(fnEntryIndent).append(rawH)
				.append(" = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")
				.append(regStr).append(", i32 ").append(regStr).append(", i32 ")
				.append(spaceStr).append(", i8 2 }, i32 ")
				.append(regStr).append(", i1 false)\n");
			entryHandleCode.append(fnEntryIndent).append(entryIniHandle)
				.append(" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ")
				.append(rawH).append(", %dx.types.ResourceProperties { i32 13, i32 ")
				.append(std::to_string(kPbIniParamsRootCbvSizeBytes)).append(" })\n");
		} else {
			entryHandleCode.append(fnEntryIndent).append(entryIniHandle)
				.append(" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 ")
				.append(std::to_string(iniParamsCbvRangeId)).append(", i32 ")
				.append(std::to_string(kPbIniParamsRootCbvReg)).append(", i1 false)\n");
		}
		edits.push_back({ fnOpenLineEnd, fnOpenLineEnd, editSeq++, std::move(entryHandleCode) });
	}

	std::vector<std::string> entryAuxHandles;
	if (needsAuxSrvs) {
		entryAuxHandles.resize(auxSrvCount);
		std::string auxHandleCode;
		const std::string spaceStr = std::to_string(kPbAuxSrvSpace);
		for (uint32_t k = 0; k < auxSrvCount; ++k) {
			entryAuxHandles[k] = "%pb_ep_auxh_" + std::to_string(k);
			const std::string regStr = std::to_string(k);
			if (dxilMinor >= 6) {
				const std::string rawH = "%pb_ep_auxh_raw_" + std::to_string(k);
				auxHandleCode.append(fnEntryIndent).append(rawH)
					.append(" = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")
					.append(regStr).append(", i32 ").append(regStr).append(", i32 ")
					.append(spaceStr).append(", i8 0 }, i32 ")
					.append(regStr).append(", i1 false)\n");
				auxHandleCode.append(fnEntryIndent).append(entryAuxHandles[k])
					.append(" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ")
					.append(rawH).append(", %dx.types.ResourceProperties { i32 2, i32 1033 })\n");
			} else {
				auxHandleCode.append(fnEntryIndent).append(entryAuxHandles[k])
					.append(" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ")
					.append(std::to_string(auxSrvRangeIds[k])).append(", i32 ")
					.append(regStr).append(", i1 false)\n");
			}
		}
		edits.push_back({ fnOpenLineEnd, fnOpenLineEnd, editSeq++, std::move(auxHandleCode) });
	}

	// Discover SRV handles and primary @dx.op.sample calls for requested texture slots.
	std::unordered_set<uint32_t> requestedTexSlots(epilogue.texSampleSlots.begin(), epilogue.texSampleSlots.end());
	for (const auto &uv : epilogue.texUvStOverrides)
		requestedTexSlots.insert(uv.texSlot);
	for (const auto &mk : epilogue.texMaskOverrides)
		requestedTexSlots.insert(mk.texSlot);
	if (epilogue.albedoNdvBasis.enabled) {
		requestedTexSlots.insert(epilogue.albedoNdvBasis.texSlot);
		requestedTexSlots.insert(4u); // NormalMap slot for perturbed world normal N discovery
	}

	std::unordered_map<uint32_t, ResolvedTexSampleInfo> resolvedTexBySlot;
	if (!requestedTexSlots.empty()) {
		std::unordered_map<std::string, uint32_t> rawBindSrvByHandle;
		std::unordered_map<uint32_t, std::string> srvHandleBySlot;

		for (const auto &ln : fnLines) {
			std::string_view lhs, rhs;
			if (!TryParseSsaAssignment(TrimAscii(ln.raw), lhs, rhs))
				continue;
			uint32_t slot = 0;
			if (TryMatchSrvCreateHandleSlot(rhs, slot)) {
				if (rhs.find("@dx.op.createHandleFromBinding(") != std::string_view::npos)
					rawBindSrvByHandle[std::string(lhs)] = slot;
				else if (requestedTexSlots.contains(slot) && !srvHandleBySlot.contains(slot))
					srvHandleBySlot[slot] = std::string(lhs);
				continue;
			}
			std::string rawSrc;
			if (TryMatchAnnotateHandleSource(rhs, rawSrc)) {
				const auto it = rawBindSrvByHandle.find(rawSrc);
				if (it != rawBindSrvByHandle.end() && requestedTexSlots.contains(it->second) &&
					!srvHandleBySlot.contains(it->second)) {
					srvHandleBySlot[it->second] = std::string(lhs);
				}
			}
		}

		for (uint32_t slot : requestedTexSlots) {
			ResolvedTexSampleInfo info{};
			const auto hIt = srvHandleBySlot.find(slot);
			if (hIt == srvHandleBySlot.end()) {
				resolvedTexBySlot[slot] = std::move(info);
				continue;
			}
			const std::string &srvH = hIt->second;
			for (size_t i = 0; i < fnLines.size(); ++i) {
				std::string_view lhs, rhs;
				if (!TryParseSsaAssignment(TrimAscii(fnLines[i].raw), lhs, rhs))
					continue;
				if (!IsSampleCallOnHandle(rhs, srvH))
					continue;

				info.found = true;
				info.sampleLineIdx = i;
				info.sampleBlockId = fnLines[i].blockId;
				info.sampleSsa = std::string(lhs);
				info.srvHandle = srvH;
				info.sampleCallRhs = std::string(rhs);

				std::array<bool, 4> haveComp{ false, false, false, false };
				for (size_t j = i + 1; j < fnLines.size() && fnLines[j].blockId == info.sampleBlockId; ++j) {
					std::string_view elhs, erhs;
					if (!TryParseSsaAssignment(TrimAscii(fnLines[j].raw), elhs, erhs))
						continue;
					std::string srcSsa;
					uint32_t compIdx = 0;
					if (TryMatchExtractValueIndex(erhs, "extractvalue %dx.types.ResRet.f32 ", srcSsa, compIdx) &&
						srcSsa == info.sampleSsa && compIdx < 4u && !haveComp[compIdx]) {
						haveComp[compIdx] = true;
						info.rgbaTokens[compIdx] = std::string(elhs);
						info.extractLineIdx[compIdx] = j;
					}
				}

				std::string synthExtracts;
				for (uint32_t c = 0; c < 4u; ++c) {
					if (!haveComp[c]) {
						const std::string syn = "%pb_tex" + std::to_string(slot) + "_c" + std::to_string(c);
						info.rgbaTokens[c] = syn;
						info.extractLineIdx[c] = i;
						synthExtracts.append(fnLines[i].indent).append(syn)
							.append(" = extractvalue %dx.types.ResRet.f32 ")
							.append(info.sampleSsa).append(", ").append(std::to_string(c)).push_back('\n');
					}
				}
				if (!synthExtracts.empty()) {
					edits.push_back({ fnLines[i].lineEnd, fnLines[i].lineEnd, editSeq++, std::move(synthExtracts) });
				}
				break;
			}
			resolvedTexBySlot[slot] = std::move(info);
		}
	}

	bool midHookPatched = false;
	// Mid-shader Hook 1: Splice UV _ST (scale.xy, offset.zw) cbuffer overrides feeding t<slot>.Sample.
	for (size_t uvIdx = 0; uvIdx < epilogue.texUvStOverrides.size(); ++uvIdx) {
		const auto &uv = epilogue.texUvStOverrides[uvIdx];
		const auto it = resolvedTexBySlot.find(uv.texSlot);
		if (it == resolvedTexBySlot.end() || !it->second.found)
			continue;
		const ResolvedTexSampleInfo &sInfo = it->second;

		size_t windowStart = sInfo.sampleLineIdx;
		while (windowStart > 0 && fnLines[windowStart - 1].blockId == sInfo.sampleBlockId) {
			std::string_view plhs, prhs;
			if (TryParseSsaAssignment(TrimAscii(fnLines[windowStart - 1].raw), plhs, prhs) &&
				prhs.starts_with("call %dx.types.ResRet.f32 @dx.op.sample")) {
				break;
			}
			--windowStart;
		}

		std::vector<CbufExtractGroup> candidates;
		std::unordered_map<std::string, size_t> candIdxBySsa;
		for (size_t i = windowStart; i < sInfo.sampleLineIdx; ++i) {
			std::string_view lhs, rhs;
			if (!TryParseSsaAssignment(TrimAscii(fnLines[i].raw), lhs, rhs))
				continue;
			if (rhs.starts_with("call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(")) {
				candIdxBySsa[std::string(lhs)] = candidates.size();
				CbufExtractGroup grp{};
				grp.loadLineIdx = i;
				grp.loadSsa = std::string(lhs);
				candidates.push_back(std::move(grp));
				continue;
			}
			std::string srcSsa;
			uint32_t compIdx = 0;
			if (TryMatchExtractValueIndex(rhs, "extractvalue %dx.types.CBufRet.f32 ", srcSsa, compIdx) && compIdx < 4u) {
				const auto cIt = candIdxBySsa.find(srcSsa);
				if (cIt != candIdxBySsa.end()) {
					auto &grp = candidates[cIt->second];
					if (grp.compLineIdx[compIdx] == SIZE_MAX) {
						grp.compSsa[compIdx] = std::string(lhs);
						grp.compLineIdx[compIdx] = i;
					}
				}
			}
		}

		const CbufExtractGroup *matchedSt = nullptr;
		for (auto rIt = candidates.rbegin(); rIt != candidates.rend(); ++rIt) {
			if (rIt->compLineIdx[0] == SIZE_MAX || rIt->compLineIdx[1] == SIZE_MAX ||
				rIt->compLineIdx[2] == SIZE_MAX || rIt->compLineIdx[3] == SIZE_MAX) {
				continue;
			}
			std::array<bool, 2> sawMul{ false, false };
			std::array<bool, 2> sawAdd{ false, false };
			for (size_t k = rIt->loadLineIdx + 1; k <= sInfo.sampleLineIdx; ++k) {
				std::string_view klhs, krhs;
				if (!TryParseSsaAssignment(TrimAscii(fnLines[k].raw), klhs, krhs))
					continue;
				const bool isMulOrFmad = krhs.starts_with("fmul ") ||
					krhs.find("@dx.op.tertiary.f32(i32 46,") != std::string_view::npos;
				const bool isAddOrFmad = krhs.starts_with("fadd ") ||
					krhs.find("@dx.op.tertiary.f32(i32 46,") != std::string_view::npos;
				if (isMulOrFmad) {
					if (LineContainsExactSsaToken(krhs, rIt->compSsa[0])) sawMul[0] = true;
					if (LineContainsExactSsaToken(krhs, rIt->compSsa[1])) sawMul[1] = true;
				}
				if (isAddOrFmad) {
					if (LineContainsExactSsaToken(krhs, rIt->compSsa[2])) sawAdd[0] = true;
					if (LineContainsExactSsaToken(krhs, rIt->compSsa[3])) sawAdd[1] = true;
				}
			}
			if (sawMul[0] && sawMul[1] && sawAdd[0] && sawAdd[1]) {
				matchedSt = &(*rIt);
				break;
			}
		}

		if (!matchedSt)
			continue;

		const std::string pfx = "%pb_uv" + std::to_string(uvIdx) + "_";
		const std::string &ind = fnLines[matchedSt->loadLineIdx].indent;
		std::string setupCode;
		for (uint32_t c = 0; c < 4u; ++c) {
			setupCode.append(ind).append(pfx).append("orig").append(std::to_string(c))
				.append(" = extractvalue %dx.types.CBufRet.f32 ").append(matchedSt->loadSsa)
				.append(", ").append(std::to_string(c)).push_back('\n');
		}
		setupCode.append(ind).append(pfx).append("cl = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ")
			.append(entryIniHandle).append(", i32 ").append(std::to_string(uv.condSlot)).append(")\n");
		setupCode.append(ind).append(pfx).append("cv = extractvalue %dx.types.CBufRet.f32 ").append(pfx).append("cl, ")
			.append(std::to_string(uv.condComp)).push_back('\n');
		setupCode.append(ind).append(pfx).append("ok = fcmp fast ").append(uv.condOp).append(" float ")
			.append(pfx).append("cv, ").append(uv.condVal).push_back('\n');
		setupCode.append(ind).append(pfx).append("ul = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ")
			.append(entryIniHandle).append(", i32 ").append(std::to_string(uv.uvSlot)).append(")\n");
		for (uint32_t c = 0; c < 4u; ++c) {
			setupCode.append(ind).append(pfx).append("u").append(std::to_string(c))
				.append(" = extractvalue %dx.types.CBufRet.f32 ").append(pfx).append("ul, ")
				.append(std::to_string(c)).push_back('\n');
		}
		edits.push_back({ fnLines[matchedSt->loadLineIdx].lineEnd, fnLines[matchedSt->loadLineIdx].lineEnd, editSeq++, std::move(setupCode) });

		for (uint32_t c = 0; c < 4u; ++c) {
			const size_t eLineIdx = matchedSt->compLineIdx[c];
			std::string selLine;
			selLine.append(fnLines[eLineIdx].indent).append(matchedSt->compSsa[c])
				.append(" = select i1 ").append(pfx).append("ok, float ")
				.append(pfx).append("u").append(std::to_string(c)).append(", float ")
				.append(pfx).append("orig").append(std::to_string(c)).push_back('\n');
			edits.push_back({ fnLines[eLineIdx].lineStart, fnLines[eLineIdx].lineEnd, editSeq++, std::move(selLine) });
		}
		midHookPatched = true;
	}

	// Mid-shader Hook 2: Splice single-channel texture mask override (`r0.x = dot(r3, icb[...]); if (cond) r0.x = eldArt.w;`).
	for (size_t mkIdx = 0; mkIdx < epilogue.texMaskOverrides.size(); ++mkIdx) {
		const auto &mk = epilogue.texMaskOverrides[mkIdx];
		const auto it = resolvedTexBySlot.find(mk.texSlot);
		if (it == resolvedTexBySlot.end() || !it->second.found || mk.srcComp >= 4u)
			continue;
		const ResolvedTexSampleInfo &sInfo = it->second;
		const std::string &overrideValTok = sInfo.rgbaTokens[mk.srcComp];

		// Map GEP pointers -> base `[4 x float]* %alloca` and detect the first `[4 x float]*` populated with `sInfo.rgbaTokens`.
		std::unordered_map<std::string, std::string> gepBaseAlloca;
		std::unordered_map<std::string, uint8_t> allocaStoredMask;
		std::string targetMaskAlloca;
		size_t loadLineIdx = SIZE_MAX;
		std::string loadedSsa;

		for (size_t i = sInfo.sampleLineIdx + 1; i < fnLines.size(); ++i) {
			const std::string_view tr = TrimAscii(fnLines[i].raw);
			std::string_view lhs, rhs;
			if (TryParseSsaAssignment(tr, lhs, rhs)) {
				if (rhs.starts_with("call %dx.types.ResRet.f32 @dx.op.sample"))
					break;
				if (rhs.find("getelementptr") != std::string_view::npos &&
					rhs.find("[4 x float], [4 x float]* ") != std::string_view::npos) {
					static constexpr std::string_view kArrPtr = "[4 x float]* ";
					const size_t p = rhs.find(kArrPtr);
					if (p != std::string_view::npos) {
						std::string_view rest = rhs.substr(p + kArrPtr.size());
						const size_t c = rest.find(',');
						if (c != std::string_view::npos)
							gepBaseAlloca[std::string(lhs)] = std::string(TrimAscii(rest.substr(0, c)));
					}
					continue;
				}
				if (!targetMaskAlloca.empty() && rhs.starts_with("load float, float* ")) {
					std::string_view rest = rhs.substr(std::string_view("load float, float* ").size());
					const size_t c = rest.find(',');
					const std::string ptrTok(TrimAscii(c == std::string_view::npos ? rest : rest.substr(0, c)));
					const auto gIt = gepBaseAlloca.find(ptrTok);
					if (gIt != gepBaseAlloca.end() && gIt->second == targetMaskAlloca) {
						loadLineIdx = i;
						loadedSsa = std::string(lhs);
						break;
					}
				}
			} else if (targetMaskAlloca.empty() && tr.starts_with("store float ")) {
				std::string_view rest = tr.substr(std::string_view("store float ").size());
				const size_t c1 = rest.find(',');
				if (c1 == std::string_view::npos)
					continue;
				const std::string valTok(TrimAscii(rest.substr(0, c1)));
				rest = TrimAscii(rest.substr(c1 + 1));
				if (!rest.starts_with("float* "))
					continue;
				rest = rest.substr(std::string_view("float* ").size());
				const size_t c2 = rest.find(',');
				const std::string ptrTok(TrimAscii(c2 == std::string_view::npos ? rest : rest.substr(0, c2)));
				const auto gIt = gepBaseAlloca.find(ptrTok);
				if (gIt == gepBaseAlloca.end())
					continue;
				for (uint32_t comp = 0; comp < 4u; ++comp) {
					if (valTok == sInfo.rgbaTokens[comp]) {
						uint8_t &m = allocaStoredMask[gIt->second];
						m |= static_cast<uint8_t>(1u << comp);
						if (m == 0xFu)
							targetMaskAlloca = gIt->second;
					}
				}
			}
		}

		if (loadLineIdx == SIZE_MAX || loadedSsa.empty())
			continue;

		// Check if `loadedSsa` is inside a conditional load sub-block that merges into a single scalar `phi` at the next block.
		size_t targetDefLineIdx = loadLineIdx;
		size_t injectAfterLineIdx = loadLineIdx;
		std::string targetDefSsa = loadedSsa;

		if (fnLines[loadLineIdx].blockId != sInfo.sampleBlockId) {
			const size_t loadBlk = fnLines[loadLineIdx].blockId;
			if (loadBlk < cfgSuccs.size() && cfgSuccs[loadBlk].size() == 1) {
				const size_t mergeBlk = cfgSuccs[loadBlk][0];
				std::vector<size_t> floatPhiLines;
				size_t lastAnyPhiLine = SIZE_MAX;
				size_t matchingPhiLine = SIZE_MAX;
				std::string matchingPhiLhs;
				for (size_t k = loadLineIdx + 1; k < fnLines.size(); ++k) {
					if (fnLines[k].blockId != mergeBlk) {
						if (fnLines[k].blockId > mergeBlk)
							break;
						continue;
					}
					std::string_view plhs, prhs;
					if (TryParseSsaAssignment(TrimAscii(fnLines[k].raw), plhs, prhs) &&
						prhs.starts_with("phi ")) {
						lastAnyPhiLine = k;
						if (prhs.starts_with("phi float ")) {
							floatPhiLines.push_back(k);
							if (LineContainsExactSsaToken(prhs, loadedSsa)) {
								matchingPhiLine = k;
								matchingPhiLhs = std::string(plhs);
							}
						}
					}
				}
				if (floatPhiLines.size() == 1 && matchingPhiLine != SIZE_MAX && lastAnyPhiLine != SIZE_MAX) {
					targetDefLineIdx = matchingPhiLine;
					injectAfterLineIdx = lastAnyPhiLine;
					targetDefSsa = std::move(matchingPhiLhs);
				}
			}
		}

		if (!BlockDominates(cfgSuccs, sInfo.sampleBlockId, fnLines[injectAfterLineIdx].blockId))
			continue;

		const std::string pfx = "%pb_msk" + std::to_string(mkIdx) + "_";
		std::string effectiveOverrideTok = overrideValTok;
		if (fnLines[injectAfterLineIdx].blockId == sInfo.sampleBlockId &&
			sInfo.extractLineIdx[mk.srcComp] >= injectAfterLineIdx) {
			effectiveOverrideTok = pfx + "src";
			std::string domExtract;
			domExtract.append(fnLines[sInfo.sampleLineIdx].indent).append(effectiveOverrideTok)
				.append(" = extractvalue %dx.types.ResRet.f32 ").append(sInfo.sampleSsa)
				.append(", ").append(std::to_string(mk.srcComp)).push_back('\n');
			edits.push_back({ fnLines[sInfo.sampleLineIdx].lineEnd, fnLines[sInfo.sampleLineIdx].lineEnd,
				editSeq++, std::move(domExtract) });
		}

		const std::string rawDefSsa = pfx + "raw";
		std::string rewrittenDefLine = fnLines[targetDefLineIdx].raw;
		const size_t eqPos = rewrittenDefLine.find('=');
		const size_t lhsPos = rewrittenDefLine.find(targetDefSsa);
		if (lhsPos == std::string::npos || (eqPos != std::string::npos && lhsPos >= eqPos))
			continue;
		rewrittenDefLine.replace(lhsPos, targetDefSsa.size(), rawDefSsa);
		rewrittenDefLine.push_back('\n');
		edits.push_back({ fnLines[targetDefLineIdx].lineStart, fnLines[targetDefLineIdx].lineEnd, editSeq++, std::move(rewrittenDefLine) });

		const std::string &ind = fnLines[injectAfterLineIdx].indent;
		std::string selCode;
		selCode.append(ind).append(pfx).append("cl = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ")
			.append(entryIniHandle).append(", i32 ").append(std::to_string(mk.condSlot)).append(")\n");
		selCode.append(ind).append(pfx).append("cv = extractvalue %dx.types.CBufRet.f32 ").append(pfx).append("cl, ")
			.append(std::to_string(mk.condComp)).push_back('\n');
		selCode.append(ind).append(pfx).append("ok = fcmp fast ").append(mk.condOp).append(" float ")
			.append(pfx).append("cv, ").append(mk.condVal).push_back('\n');
		selCode.append(ind).append(targetDefSsa).append(" = select i1 ").append(pfx).append("ok, float ")
			.append(effectiveOverrideTok).append(", float ").append(rawDefSsa).push_back('\n');
		edits.push_back({ fnLines[injectAfterLineIdx].lineEnd, fnLines[injectAfterLineIdx].lineEnd, editSeq++, std::move(selCode) });
		midHookPatched = true;
	}

	// Mid-shader Hook 3: Real-time view-dependent 3-node sqrt(|dot(N,V)|) Albedo optical basis interpolation.
	bool albedoNdvBasisPatched = false;
	if (epilogue.albedoNdvBasis.enabled) {
		const auto &basis = epilogue.albedoNdvBasis;
		const auto tIt = resolvedTexBySlot.find(basis.texSlot);
		if (tIt == resolvedTexBySlot.end() || !tIt->second.found ||
			basis.auxGrazeSlot >= entryAuxHandles.size() || basis.auxFaceSlot >= entryAuxHandles.size()) {
			diagnostics = "albedo_ndv_basis: target diffuse texture sample not found";
			return {};
		}
		const ResolvedTexSampleInfo &diffInfo = tIt->second;

		// 1. Collect all loadInput SSAs (with sigId, col) and cbufferLoadLegacy extract chains.
		std::unordered_map<std::string, AlbedoLoadInputMeta> loadInputsBySsa;
		std::unordered_map<std::string, std::pair<std::string, uint32_t>> cbLoadInfoBySsa; // loadSsa -> (cbHandle, row)
		std::unordered_map<std::string, size_t> ssaDefLine;
		std::unordered_map<std::string, AlbedoCbExtractMeta> cbExtractsBySsa;

		for (size_t i = 0; i < fnLines.size(); ++i) {
			std::string_view lhs, rhs;
			if (!TryParseSsaAssignment(TrimAscii(fnLines[i].raw), lhs, rhs))
				continue;
			ssaDefLine[std::string(lhs)] = i;
			static constexpr std::string_view kLoadIn = "call float @dx.op.loadInput.f32(";
			if (rhs.starts_with(kLoadIn)) {
				std::string_view args = rhs.substr(kLoadIn.size());
				const size_t rp = args.find(')');
				if (rp != std::string_view::npos) {
					args = args.substr(0, rp);
					std::array<std::string_view, 5> parts{};
					bool okParts = true;
					for (size_t k = 0; k < 5; ++k) {
						const size_t c = args.find(',');
						if (k < 4) {
							if (c == std::string_view::npos) { okParts = false; break; }
							parts[k] = TrimAscii(args.substr(0, c));
							args.remove_prefix(c + 1);
						} else {
							parts[k] = TrimAscii(args);
						}
					}
					uint32_t op = 0, sig = 0, col = 0;
					if (okParts && parts[0].starts_with("i32 ") && parts[1].starts_with("i32 ") &&
						parts[3].starts_with("i8 ") &&
						ParseUint32Token(parts[0].substr(4), op) && op == 4u &&
						ParseUint32Token(parts[1].substr(4), sig) &&
						ParseUint32Token(parts[3].substr(3), col)) {
						loadInputsBySsa[std::string(lhs)] = { i, fnLines[i].blockId, sig, col };
					}
				}
				continue;
			}
			static constexpr std::string_view kCbLoad = "call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(";
			if (rhs.starts_with(kCbLoad)) {
				std::string_view args = rhs.substr(kCbLoad.size());
				const size_t rp = args.find(')');
				if (rp != std::string_view::npos) {
					args = args.substr(0, rp);
					const size_t c0 = args.find(',');
					const size_t c1 = c0 == std::string_view::npos ? std::string_view::npos : args.find(',', c0 + 1);
					if (c0 != std::string_view::npos && c1 != std::string_view::npos) {
						std::string_view hPart = TrimAscii(args.substr(c0 + 1, c1 - c0 - 1));
						std::string_view rowPart = TrimAscii(args.substr(c1 + 1));
						static constexpr std::string_view kHTy = "%dx.types.Handle ";
						uint32_t row = 0;
						if (hPart.starts_with(kHTy) && rowPart.starts_with("i32 ") &&
							ParseUint32Token(rowPart.substr(4), row)) {
							cbLoadInfoBySsa[std::string(lhs)] = { std::string(TrimAscii(hPart.substr(kHTy.size()))), row };
						}
					}
				}
				continue;
			}
			std::string cbSrc;
			uint32_t cbComp = 0;
			if (TryMatchExtractValueIndex(rhs, "extractvalue %dx.types.CBufRet.f32 ", cbSrc, cbComp) && cbComp < 4u) {
				const auto cbIt = cbLoadInfoBySsa.find(cbSrc);
				if (cbIt != cbLoadInfoBySsa.end()) {
					const auto hDef = ssaDefLine.find(cbIt->second.first);
					cbExtractsBySsa[std::string(lhs)] = {
						cbSrc, cbIt->second.first, cbIt->second.second, cbComp,
						hDef != ssaDefLine.end() ? hDef->second : SIZE_MAX
					};
				}
			}
		}

		// Helper: find Rsqrt + 3 fmul normalized vector starting in range [startIdx, endIdx).
		const auto findNormalizedVec3 = [&](size_t startIdx, size_t endIdx, size_t reqBlockId,
			std::array<std::string, 3> &outVec, size_t &outReadyIdx,
			const std::string &excludeRsqrt = {}) -> bool {
			const size_t limit = (std::min)(endIdx, fnLines.size());
			for (size_t i = startIdx; i < limit; ++i) {
				if (reqBlockId != SIZE_MAX && fnLines[i].blockId != reqBlockId)
					continue;
				std::string_view lhs, rhs;
				if (!TryParseSsaAssignment(TrimAscii(fnLines[i].raw), lhs, rhs))
					continue;
				if (rhs.find("@dx.op.unary.f32(i32 25,") == std::string_view::npos)
					continue;
				const std::string rsqrtSsa(lhs);
				if (!excludeRsqrt.empty() && rsqrtSsa == excludeRsqrt)
					continue;
				std::array<std::string, 3> comps{};
				size_t foundCount = 0;
				size_t lastIdx = i;
				for (size_t j = i + 1; j < (std::min)(i + 12, fnLines.size()) && foundCount < 3; ++j) {
					if (fnLines[j].blockId != fnLines[i].blockId)
						break;
					FmulBinaryDef fm{};
					if (TryParseFmulLine(fnLines[j].raw, fm) && (fm.opA == rsqrtSsa || fm.opB == rsqrtSsa)) {
						comps[foundCount++] = fm.lhs;
						lastIdx = j;
					}
				}
				if (foundCount == 3) {
					outVec = comps;
					outReadyIdx = lastIdx;
					return true;
				}
			}
			return false;
		};

		// 2. Locate target diffuse RGB tokens (direct t<slot> RGB or 1-use tint fmul triplet) FIRST
		//    so World Normal N selection knows the exact firstTargetUse ceiling.
		const std::array<std::string, 3> midRgb{ diffInfo.rgbaTokens[0], diffInfo.rgbaTokens[1], diffInfo.rgbaTokens[2] };
		const std::array<size_t, 3> midDefLine{ diffInfo.extractLineIdx[0], diffInfo.extractLineIdx[1], diffInfo.extractLineIdx[2] };
		if (midDefLine[0] == SIZE_MAX || midDefLine[1] == SIZE_MAX || midDefLine[2] == SIZE_MAX) {
			diagnostics = "albedo_ndv_basis: diffuse RGB extractvalues not found";
			return {};
		}

		const auto collectUses = [&](const std::string &tok, size_t afterLine) -> std::vector<size_t> {
			std::vector<size_t> u;
			for (size_t k = afterLine + 1; k < fnLines.size(); ++k) {
				if (LineContainsExactSsaToken(fnLines[k].raw, tok))
					u.push_back(k);
			}
			return u;
		};

		std::array<std::vector<size_t>, 3> directUses;
		size_t firstDirectUse = SIZE_MAX;
		for (int c = 0; c < 3; ++c) {
			directUses[c] = collectUses(midRgb[c], midDefLine[c]);
			if (!directUses[c].empty())
				firstDirectUse = (std::min)(firstDirectUse, directUses[c].front());
		}
		if (firstDirectUse == SIZE_MAX) {
			diagnostics = "albedo_ndv_basis: diffuse RGB is unused";
			return {};
		}

		bool spliceAtTint = false;
		std::array<std::string, 3> targetRgb = midRgb;
		std::array<size_t, 3> targetDefLine = midDefLine;
		std::array<std::string, 3> tintFactor{};
		size_t firstTargetUse = firstDirectUse;
		std::array<std::vector<size_t>, 3> targetUses = directUses;

		// Check single-use fmul tint hop (ZZZ Character PS multiplies t3.rgb by cb tint right after t3 sample).
		if (directUses[0].size() == 1 && directUses[1].size() == 1 && directUses[2].size() == 1) {
			std::array<FmulBinaryDef, 3> tintFmuls{};
			bool allFmul = true;
			for (int c = 0; c < 3; ++c) {
				const size_t uLine = directUses[c].front();
				if (fnLines[uLine].blockId != diffInfo.sampleBlockId ||
					!TryParseFmulLine(fnLines[uLine].raw, tintFmuls[c])) {
					allFmul = false;
					break;
				}
			}
			if (allFmul) {
				std::array<std::vector<size_t>, 3> tUses;
				size_t firstTUse = SIZE_MAX;
				for (int c = 0; c < 3; ++c) {
					tUses[c] = collectUses(tintFmuls[c].lhs, directUses[c].front());
					if (!tUses[c].empty())
						firstTUse = (std::min)(firstTUse, tUses[c].front());
				}
				if (firstTUse != SIZE_MAX) {
					spliceAtTint = true;
					for (int c = 0; c < 3; ++c) {
						targetRgb[c] = tintFmuls[c].lhs;
						targetDefLine[c] = directUses[c].front();
						tintFactor[c] = (tintFmuls[c].opA == midRgb[c]) ? tintFmuls[c].opB : tintFmuls[c].opA;
					}
					firstTargetUse = firstTUse;
					targetUses = std::move(tUses);
				}
			}
		}

		// 3. Discover World Normal N (prefer perturbed normal after t4 NormalMap if ready before firstTargetUse;
		//    otherwise fall back to dominating geometric normal TBN col 2 or normalized vec3).
		bool hasN = false;
		std::array<std::string, 3> nVec{};
		size_t nReadyLineIdx = 0;
		bool synthesizeNFromGeom = false;
		std::array<std::string, 3> geomNSrc{};

		if (const auto t4It = resolvedTexBySlot.find(4u);
			t4It != resolvedTexBySlot.end() && t4It->second.found &&
			BlockDominates(cfgSuccs, t4It->second.sampleBlockId, diffInfo.sampleBlockId)) {
			std::array<std::string, 3> candN{};
			size_t candReady = SIZE_MAX;
			if (findNormalizedVec3(t4It->second.sampleLineIdx + 1, t4It->second.sampleLineIdx + 120,
				t4It->second.sampleBlockId, candN, candReady) &&
				(t4It->second.sampleBlockId != diffInfo.sampleBlockId || candReady < firstTargetUse)) {
				nVec = candN;
				nReadyLineIdx = candReady;
				hasN = true;
			}
		}
		if (!hasN) {
			// Fallback: check for 3 dominating loadInput geometric normal components (sig 2/3/4 col 2, e.g. entry block 0).
			std::array<std::string, 3> col2BySig{};
			size_t maxDef = 0;
			for (const auto &[ssa, meta] : loadInputsBySsa) {
				if (BlockDominates(cfgSuccs, meta.blockId, diffInfo.sampleBlockId) &&
					meta.col == 2u && meta.sigId >= 2u && meta.sigId <= 4u &&
					(meta.blockId != diffInfo.sampleBlockId || meta.lineIdx < firstTargetUse)) {
					col2BySig[meta.sigId - 2u] = ssa;
					maxDef = (std::max)(maxDef, meta.lineIdx);
				}
			}
			if (!col2BySig[0].empty() && !col2BySig[1].empty() && !col2BySig[2].empty()) {
				geomNSrc = col2BySig;
				nReadyLineIdx = maxDef;
				synthesizeNFromGeom = true;
				hasN = true;
			}
		}
		if (!hasN) {
			// Fallback for simpler/synthetic shaders: first normalized vec3 in sample block before firstTargetUse.
			std::array<std::string, 3> candN{};
			size_t candReady = SIZE_MAX;
			if (findNormalizedVec3(0, firstTargetUse, diffInfo.sampleBlockId, candN, candReady)) {
				nVec = candN;
				nReadyLineIdx = candReady;
				hasN = true;
			}
		}
		if (!hasN) {
			diagnostics = "albedo_ndv_basis: unable to locate world normal N";
			return {};
		}

		// 4. Discover World View V (via camPos cbuffer - worldPos loadInput fsub chain).
		//    Note: in ZZZ 3.4 toonFragment shaders, loadInput(worldPos) and createHandle(cb) live in entry block 0
		//    while t3 Diffuse is sampled in block 2/4 after the Bayer dither discard branch, so check dominance!
		bool hasV = false;
		bool useExistingV = false;
		std::array<std::string, 3> vVec{};
		size_t vReadyLineIdx = SIZE_MAX;
		std::string camCbHandle;
		uint32_t camCbRow = 0;
		size_t camCbHandleLineIdx = SIZE_MAX;
		std::array<std::string, 3> worldPosSsa{};
		size_t worldPosMaxLineIdx = 0;

		for (size_t i = 0; i + 2 < fnLines.size(); ++i) {
			std::string_view l0, r0, l1, r1, l2, r2;
			if (!TryParseSsaAssignment(TrimAscii(fnLines[i].raw), l0, r0) ||
				!TryParseSsaAssignment(TrimAscii(fnLines[i + 1].raw), l1, r1) ||
				!TryParseSsaAssignment(TrimAscii(fnLines[i + 2].raw), l2, r2))
				continue;
			std::string a0, b0, a1, b1, a2, b2;
			if (!TryParseBinaryFloatOp(r0, "fsub ", a0, b0) ||
				!TryParseBinaryFloatOp(r1, "fsub ", a1, b1) ||
				!TryParseBinaryFloatOp(r2, "fsub ", a2, b2))
				continue;
			const auto c0 = cbExtractsBySsa.find(a0);
			const auto c1 = cbExtractsBySsa.find(a1);
			const auto c2 = cbExtractsBySsa.find(a2);
			const auto w0 = loadInputsBySsa.find(b0);
			const auto w1 = loadInputsBySsa.find(b1);
			const auto w2 = loadInputsBySsa.find(b2);
			if (c0 == cbExtractsBySsa.end() || c1 == cbExtractsBySsa.end() || c2 == cbExtractsBySsa.end() ||
				w0 == loadInputsBySsa.end() || w1 == loadInputsBySsa.end() || w2 == loadInputsBySsa.end())
				continue;
			if (c0->second.cbLoadSsa != c1->second.cbLoadSsa || c0->second.cbLoadSsa != c2->second.cbLoadSsa)
				continue;
			if (c0->second.comp != 0u || c1->second.comp != 1u || c2->second.comp != 2u)
				continue;
			if (!BlockDominates(cfgSuccs, w0->second.blockId, diffInfo.sampleBlockId) ||
				!BlockDominates(cfgSuccs, w1->second.blockId, diffInfo.sampleBlockId) ||
				!BlockDominates(cfgSuccs, w2->second.blockId, diffInfo.sampleBlockId))
				continue;
			if (c0->second.cbHandleLineIdx != SIZE_MAX &&
				!BlockDominates(cfgSuccs, fnLines[c0->second.cbHandleLineIdx].blockId, diffInfo.sampleBlockId))
				continue;
			camCbHandle = c0->second.cbHandle;
			camCbRow = c0->second.cbRow;
			camCbHandleLineIdx = c0->second.cbHandleLineIdx;
			worldPosSsa = { b0, b1, b2 };
			worldPosMaxLineIdx = 0;
			if (w0->second.blockId == diffInfo.sampleBlockId) worldPosMaxLineIdx = (std::max)(worldPosMaxLineIdx, w0->second.lineIdx);
			if (w1->second.blockId == diffInfo.sampleBlockId) worldPosMaxLineIdx = (std::max)(worldPosMaxLineIdx, w1->second.lineIdx);
			if (w2->second.blockId == diffInfo.sampleBlockId) worldPosMaxLineIdx = (std::max)(worldPosMaxLineIdx, w2->second.lineIdx);
			hasV = true;
			// Check if existing normalized V immediately follows in the same or dominating block.
			std::array<std::string, 3> existingV{};
			size_t existingVIdx = SIZE_MAX;
			if (findNormalizedVec3(i + 3, i + 20, fnLines[i].blockId, existingV, existingVIdx)) {
				vVec = existingV;
				vReadyLineIdx = existingVIdx;
			}
			break;
		}
		if (!hasV) {
			diagnostics = "albedo_ndv_basis: unable to locate world view vector V (camPos - worldPos)";
			return {};
		}

		const size_t maxTargetDefLine = (std::max)({ targetDefLine[0], targetDefLine[1], targetDefLine[2] });
		size_t insertAfterLineIdx = (std::max)(diffInfo.sampleLineIdx, maxTargetDefLine);
		if (fnLines[nReadyLineIdx].blockId == diffInfo.sampleBlockId)
			insertAfterLineIdx = (std::max)(insertAfterLineIdx, nReadyLineIdx);
		if (worldPosMaxLineIdx > 0 && fnLines[worldPosMaxLineIdx].blockId == diffInfo.sampleBlockId)
			insertAfterLineIdx = (std::max)(insertAfterLineIdx, worldPosMaxLineIdx);
		if (camCbHandleLineIdx != SIZE_MAX && fnLines[camCbHandleLineIdx].blockId == diffInfo.sampleBlockId)
			insertAfterLineIdx = (std::max)(insertAfterLineIdx, camCbHandleLineIdx);
		if (vReadyLineIdx != SIZE_MAX && fnLines[vReadyLineIdx].blockId == diffInfo.sampleBlockId &&
			vReadyLineIdx < firstTargetUse) {
			useExistingV = true;
			insertAfterLineIdx = (std::max)(insertAfterLineIdx, vReadyLineIdx);
		}
		if (fnLines[insertAfterLineIdx].blockId != diffInfo.sampleBlockId || insertAfterLineIdx >= firstTargetUse) {
			diagnostics = "albedo_ndv_basis: N/V ready point does not precede first diffuse RGB consumer";
			return {};
		}
		for (int c = 0; c < 3; ++c) {
			for (size_t uIdx : targetUses[c]) {
				if (!BlockDominates(cfgSuccs, diffInfo.sampleBlockId, fnLines[uIdx].blockId)) {
					diagnostics = "albedo_ndv_basis: splice block does not dominate all diffuse consumers";
					return {};
				}
			}
		}

		// 5. Emit auxGraze + auxFace texture samples right after t<slot> sample (identical UV, sampler, bias/derivatives).
		std::string grazeCall, faceCall;
		if (!ReplaceSampleSrvHandle(diffInfo.sampleCallRhs, diffInfo.srvHandle, entryAuxHandles[basis.auxGrazeSlot], grazeCall) ||
			!ReplaceSampleSrvHandle(diffInfo.sampleCallRhs, diffInfo.srvHandle, entryAuxHandles[basis.auxFaceSlot], faceCall)) {
			diagnostics = "albedo_ndv_basis: failed to clone diffuse sample call for aux SRVs";
			return {};
		}
		const bool hasPostMaskOps = basis.celSoften || basis.paintBlend;
		const std::string &sampInd = fnLines[diffInfo.sampleLineIdx].indent;
		std::string auxSampCode;
		auxSampCode.append(sampInd).append("%pb_ao_gs = ").append(grazeCall).push_back('\n');
		auxSampCode.append(sampInd).append("%pb_ao_g0 = extractvalue %dx.types.ResRet.f32 %pb_ao_gs, 0\n");
		auxSampCode.append(sampInd).append("%pb_ao_g1 = extractvalue %dx.types.ResRet.f32 %pb_ao_gs, 1\n");
		auxSampCode.append(sampInd).append("%pb_ao_g2 = extractvalue %dx.types.ResRet.f32 %pb_ao_gs, 2\n");
		if (hasPostMaskOps) {
			auxSampCode.append(sampInd).append("%pb_ao_g3 = extractvalue %dx.types.ResRet.f32 %pb_ao_gs, 3\n");
			auxSampCode.append(sampInd).append("%pb_ao_mask = call float @dx.op.unary.f32(i32 7, float %pb_ao_g3)\n");
		}
		auxSampCode.append(sampInd).append("%pb_ao_fs = ").append(faceCall).push_back('\n');
		auxSampCode.append(sampInd).append("%pb_ao_f0 = extractvalue %dx.types.ResRet.f32 %pb_ao_fs, 0\n");
		auxSampCode.append(sampInd).append("%pb_ao_f1 = extractvalue %dx.types.ResRet.f32 %pb_ao_fs, 1\n");
		auxSampCode.append(sampInd).append("%pb_ao_f2 = extractvalue %dx.types.ResRet.f32 %pb_ao_fs, 2\n");
		edits.push_back({ fnLines[diffInfo.sampleLineIdx].lineEnd, fnLines[diffInfo.sampleLineIdx].lineEnd, editSeq++, std::move(auxSampCode) });

		// 6. Keep original targetRgb defs intact (preserving sequential LLVM unnamed SSA numbering),
		// emit named outputs %pb_ao_out_0..2 at insertAfterLineIdx, and collect downstream use rewrites.
		const std::array<std::string, 3> savedMidToken = midRgb;
		const std::array<std::string, 3> outRgbTokens{ "%pb_ao_out_0", "%pb_ao_out_1", "%pb_ao_out_2" };
		std::map<size_t, std::string> rewrittenUseLines;
		const auto replaceExactSsaOnUseLine = [](std::string &line, std::string_view from, std::string_view to) {
			const size_t semi = line.find(';');
			const size_t eq = line.find('=');
			size_t searchStart = (eq != std::string::npos && (semi == std::string::npos || eq < semi)) ? (eq + 1) : 0;
			size_t limit = (semi == std::string::npos) ? line.size() : semi;
			const bool isPhi = (eq != std::string::npos) &&
				TrimAscii(std::string_view(line).substr(eq + 1, limit - eq - 1)).starts_with("phi ");
			size_t pos = searchStart;
			while (pos < limit && (pos = line.find(from, pos)) != std::string::npos && pos < limit) {
				const size_t after = pos + from.size();
				const bool beforeOk = (pos == searchStart) || !IsSsaIdentChar(line[pos - 1]);
				const bool afterOk = (after >= limit) || !IsSsaIdentChar(line[after]);
				bool isLabelRef = false;
				if (beforeOk && afterOk) {
					if (pos >= 6 && line.compare(pos - 6, 6, "label ") == 0)
						isLabelRef = true;
					if (isPhi) {
						size_t p = pos;
						while (p > searchStart && (line[p - 1] == ' ' || line[p - 1] == '\t')) --p;
						if (p > searchStart && line[p - 1] == ',')
							isLabelRef = true;
					}
				}
				if (beforeOk && afterOk && !isLabelRef) {
					line.replace(pos, from.size(), to);
					const ptrdiff_t delta = static_cast<ptrdiff_t>(to.size()) - static_cast<ptrdiff_t>(from.size());
					limit = static_cast<size_t>(static_cast<ptrdiff_t>(limit) + delta);
					pos += to.size();
				} else {
					pos = after;
				}
			}
		};
		for (int c = 0; c < 3; ++c) {
			for (size_t uIdx : targetUses[c]) {
				auto [it, inserted] = rewrittenUseLines.try_emplace(uIdx, fnLines[uIdx].raw);
				replaceExactSsaOnUseLine(it->second, targetRgb[c], outRgbTokens[c]);
			}
		}

		// 7. Emit N (if geom), V (if synthesized), ndv = |dot(N, V)|, monotone curvature-decomposed
		// piecewise basis (linear diffuse continuation + adaptive t^2..t^6 convex specular excess), and final RGB def.
		const float span0 = (std::max)(1.0e-4f, basis.n1 - basis.n0);
		const float span1 = (std::max)(1.0e-4f, basis.n2 - basis.n1);
		const float invSpan0 = 1.0f / span0;
		const float invSpan1 = 1.0f / span1;
		const float slopeRatio = span1 / span0;

		const std::string &ind = fnLines[insertAfterLineIdx].indent;
		std::string optCode;
		if (synthesizeNFromGeom) {
			optCode.append(ind).append("%pb_ao_nd2 = call float @dx.op.dot3.f32(i32 55, float ")
				.append(geomNSrc[0]).append(", float ").append(geomNSrc[1]).append(", float ").append(geomNSrc[2])
				.append(", float ").append(geomNSrc[0]).append(", float ").append(geomNSrc[1]).append(", float ").append(geomNSrc[2]).append(")\n");
			optCode.append(ind).append("%pb_ao_ndm = call float @dx.op.binary.f32(i32 35, float 0x3810000000000000, float %pb_ao_nd2)\n");
			optCode.append(ind).append("%pb_ao_nrs = call float @dx.op.unary.f32(i32 25, float %pb_ao_ndm)\n");
			optCode.append(ind).append("%pb_ao_nx = fmul fast float %pb_ao_nrs, ").append(geomNSrc[0]).push_back('\n');
			optCode.append(ind).append("%pb_ao_ny = fmul fast float %pb_ao_nrs, ").append(geomNSrc[1]).push_back('\n');
			optCode.append(ind).append("%pb_ao_nz = fmul fast float %pb_ao_nrs, ").append(geomNSrc[2]).push_back('\n');
			nVec = { "%pb_ao_nx", "%pb_ao_ny", "%pb_ao_nz" };
		}
		if (!useExistingV) {
			optCode.append(ind).append("%pb_ao_cam = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ")
				.append(camCbHandle).append(", i32 ").append(std::to_string(camCbRow)).append(")\n");
			optCode.append(ind).append("%pb_ao_cx = extractvalue %dx.types.CBufRet.f32 %pb_ao_cam, 0\n");
			optCode.append(ind).append("%pb_ao_cy = extractvalue %dx.types.CBufRet.f32 %pb_ao_cam, 1\n");
			optCode.append(ind).append("%pb_ao_cz = extractvalue %dx.types.CBufRet.f32 %pb_ao_cam, 2\n");
			optCode.append(ind).append("%pb_ao_dx = fsub fast float %pb_ao_cx, ").append(worldPosSsa[0]).push_back('\n');
			optCode.append(ind).append("%pb_ao_dy = fsub fast float %pb_ao_cy, ").append(worldPosSsa[1]).push_back('\n');
			optCode.append(ind).append("%pb_ao_dz = fsub fast float %pb_ao_cz, ").append(worldPosSsa[2]).push_back('\n');
			optCode.append(ind).append("%pb_ao_vd2 = call float @dx.op.dot3.f32(i32 55, float %pb_ao_dx, float %pb_ao_dy, float %pb_ao_dz, float %pb_ao_dx, float %pb_ao_dy, float %pb_ao_dz)\n");
			optCode.append(ind).append("%pb_ao_vdm = call float @dx.op.binary.f32(i32 35, float 0x3810000000000000, float %pb_ao_vd2)\n");
			optCode.append(ind).append("%pb_ao_vrs = call float @dx.op.unary.f32(i32 25, float %pb_ao_vdm)\n");
			optCode.append(ind).append("%pb_ao_vx = fmul fast float %pb_ao_vrs, %pb_ao_dx\n");
			optCode.append(ind).append("%pb_ao_vy = fmul fast float %pb_ao_vrs, %pb_ao_dy\n");
			optCode.append(ind).append("%pb_ao_vz = fmul fast float %pb_ao_vrs, %pb_ao_dz\n");
			vVec = { "%pb_ao_vx", "%pb_ao_vy", "%pb_ao_vz" };
		}

		optCode.append(ind).append("%pb_ao_dot = call float @dx.op.dot3.f32(i32 55, float ")
			.append(nVec[0]).append(", float ").append(nVec[1]).append(", float ").append(nVec[2])
			.append(", float ").append(vVec[0]).append(", float ").append(vVec[1]).append(", float ").append(vVec[2]).append(")\n");
		optCode.append(ind).append("%pb_ao_ndv_raw = call float @dx.op.unary.f32(i32 6, float %pb_ao_dot)\n");
		optCode.append(ind).append("%pb_ao_ndv_lo = call float @dx.op.binary.f32(i32 35, float ")
			.append(FormatLlvmFloatExact(basis.n0)).append(", float %pb_ao_ndv_raw)\n");
		optCode.append(ind).append("%pb_ao_ndv = call float @dx.op.binary.f32(i32 36, float ")
			.append(FormatLlvmFloatExact(basis.n2)).append(", float %pb_ao_ndv_lo)\n");
		optCode.append(ind).append("%pb_ao_is_lo = fcmp fast ole float %pb_ao_ndv, ")
			.append(FormatLlvmFloatExact(basis.n1)).push_back('\n');
		optCode.append(ind).append("%pb_ao_dn0 = fsub fast float %pb_ao_ndv, ")
			.append(FormatLlvmFloatExact(basis.n0)).push_back('\n');
		optCode.append(ind).append("%pb_ao_t0_r = fmul fast float %pb_ao_dn0, ")
			.append(FormatLlvmFloatExact(invSpan0)).push_back('\n');
		optCode.append(ind).append("%pb_ao_t0 = call float @dx.op.unary.f32(i32 7, float %pb_ao_t0_r)\n");
		optCode.append(ind).append("%pb_ao_dn1 = fsub fast float %pb_ao_ndv, ")
			.append(FormatLlvmFloatExact(basis.n1)).push_back('\n');
		optCode.append(ind).append("%pb_ao_t1_r = fmul fast float %pb_ao_dn1, ")
			.append(FormatLlvmFloatExact(invSpan1)).push_back('\n');
		optCode.append(ind).append("%pb_ao_t1 = call float @dx.op.unary.f32(i32 7, float %pb_ao_t1_r)\n");
		optCode.append(ind).append("%pb_ao_t1_2 = fmul fast float %pb_ao_t1, %pb_ao_t1\n");
		optCode.append(ind).append("%pb_ao_t1_4 = fmul fast float %pb_ao_t1_2, %pb_ao_t1_2\n");
		optCode.append(ind).append("%pb_ao_t1_6 = fmul fast float %pb_ao_t1_4, %pb_ao_t1_2\n");

		// Shared scalar convexity ratio (3x sum) drives adaptive specular lobe sharpness w_spec in [t^2, t^6].
		optCode.append(ind).append("%pb_ao_lg0 = fadd fast float %pb_ao_g0, %pb_ao_g1\n");
		optCode.append(ind).append("%pb_ao_lg = fadd fast float %pb_ao_lg0, %pb_ao_g2\n");
		optCode.append(ind).append("%pb_ao_lm0 = fadd fast float ").append(savedMidToken[0]).append(", ").append(savedMidToken[1]).push_back('\n');
		optCode.append(ind).append("%pb_ao_lm = fadd fast float %pb_ao_lm0, ").append(savedMidToken[2]).push_back('\n');
		optCode.append(ind).append("%pb_ao_lf0 = fadd fast float %pb_ao_f0, %pb_ao_f1\n");
		optCode.append(ind).append("%pb_ao_lf = fadd fast float %pb_ao_lf0, %pb_ao_f2\n");
		optCode.append(ind).append("%pb_ao_lmg = fsub fast float %pb_ao_lm, %pb_ao_lg\n");
		optCode.append(ind).append("%pb_ao_lmgp = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_lmg)\n");
		optCode.append(ind).append("%pb_ao_lfl0 = fmul fast float %pb_ao_lmgp, ").append(FormatLlvmFloatExact(slopeRatio)).push_back('\n');
		optCode.append(ind).append("%pb_ao_lfl = fadd fast float %pb_ao_lm, %pb_ao_lfl0\n");
		optCode.append(ind).append("%pb_ao_lbf = call float @dx.op.binary.f32(i32 36, float %pb_ao_lf, float %pb_ao_lfl)\n");
		optCode.append(ind).append("%pb_ao_lsp0 = fsub fast float %pb_ao_lf, %pb_ao_lbf\n");
		optCode.append(ind).append("%pb_ao_lsp = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_lsp0)\n");
		optCode.append(ind).append("%pb_ao_lfg0 = fsub fast float %pb_ao_lf, %pb_ao_lg\n");
		optCode.append(ind).append("%pb_ao_lfg = call float @dx.op.binary.f32(i32 35, float ").append(FormatLlvmFloatExact(3.0e-4f)).append(", float %pb_ao_lfg0)\n");
		optCode.append(ind).append("%pb_ao_ex = fdiv fast float %pb_ao_lsp, %pb_ao_lfg\n");
		optCode.append(ind).append("%pb_ao_ex0 = fsub fast float %pb_ao_ex, ").append(FormatLlvmFloatExact(0.40f)).push_back('\n');
		optCode.append(ind).append("%pb_ao_ex1 = fmul fast float %pb_ao_ex0, ").append(FormatLlvmFloatExact(2.50f)).push_back('\n');
		optCode.append(ind).append("%pb_ao_k = call float @dx.op.unary.f32(i32 7, float %pb_ao_ex1)\n");
		optCode.append(ind).append("%pb_ao_twd = fsub fast float %pb_ao_t1_6, %pb_ao_t1_2\n");
		optCode.append(ind).append("%pb_ao_twm = fmul fast float %pb_ao_twd, %pb_ao_k\n");
		optCode.append(ind).append("%pb_ao_wsp = fadd fast float %pb_ao_t1_2, %pb_ao_twm\n");

		std::array<std::string, 3> outBaseTokens;
		std::array<std::string, 3> outSpecTokens;
		for (int c = 0; c < 3; ++c) {
			const std::string cs = std::to_string(c);
			optCode.append(ind).append("%pb_ao_mg_").append(cs).append(" = fsub fast float ").append(savedMidToken[c]).append(", %pb_ao_g").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_lo0_").append(cs).append(" = fmul fast float %pb_ao_mg_").append(cs).append(", %pb_ao_t0\n");
			optCode.append(ind).append("%pb_ao_lo_").append(cs).append(" = fadd fast float %pb_ao_g").append(cs).append(", %pb_ao_lo0_").append(cs).push_back('\n');

			optCode.append(ind).append("%pb_ao_mgp_").append(cs).append(" = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_mg_").append(cs).append(")\n");
			optCode.append(ind).append("%pb_ao_fl0_").append(cs).append(" = fmul fast float %pb_ao_mgp_").append(cs).append(", ").append(FormatLlvmFloatExact(slopeRatio)).push_back('\n');
			optCode.append(ind).append("%pb_ao_fl_").append(cs).append(" = fadd fast float ").append(savedMidToken[c]).append(", %pb_ao_fl0_").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_bf_").append(cs).append(" = call float @dx.op.binary.f32(i32 36, float %pb_ao_f").append(cs).append(", float %pb_ao_fl_").append(cs).append(")\n");
			optCode.append(ind).append("%pb_ao_sp0_").append(cs).append(" = fsub fast float %pb_ao_f").append(cs).append(", %pb_ao_bf_").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_sp_").append(cs).append(" = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_sp0_").append(cs).append(")\n");
			optCode.append(ind).append("%pb_ao_bm_").append(cs).append(" = fsub fast float %pb_ao_bf_").append(cs).append(", ").append(savedMidToken[c]).push_back('\n');
			optCode.append(ind).append("%pb_ao_hi0_").append(cs).append(" = fmul fast float %pb_ao_bm_").append(cs).append(", %pb_ao_t1\n");
			optCode.append(ind).append("%pb_ao_hib_").append(cs).append(" = fadd fast float ").append(savedMidToken[c]).append(", %pb_ao_hi0_").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_his_").append(cs).append(" = fmul fast float %pb_ao_sp_").append(cs).append(", %pb_ao_wsp\n");

			optCode.append(ind).append("%pb_ao_b0_").append(cs).append(" = select i1 %pb_ao_is_lo, float %pb_ao_lo_").append(cs).append(", float %pb_ao_hib_").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_s0_").append(cs).append(" = select i1 %pb_ao_is_lo, float 0.000000e+00, float %pb_ao_his_").append(cs).push_back('\n');
			optCode.append(ind).append("%pb_ao_base_").append(cs).append(" = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_b0_").append(cs).append(")\n");
			optCode.append(ind).append("%pb_ao_spec_").append(cs).append(" = call float @dx.op.binary.f32(i32 35, float 0.000000e+00, float %pb_ao_s0_").append(cs).append(")\n");
			if (spliceAtTint) {
				optCode.append(ind).append("%pb_ao_tb_").append(cs).append(" = fmul fast float ").append(tintFactor[c]).append(", %pb_ao_base_").append(cs).push_back('\n');
				optCode.append(ind).append("%pb_ao_ts_").append(cs).append(" = fmul fast float ").append(tintFactor[c]).append(", %pb_ao_spec_").append(cs).push_back('\n');
				optCode.append(ind).append(outRgbTokens[c]).append(" = fadd fast float %pb_ao_tb_").append(cs).append(", %pb_ao_ts_").append(cs).push_back('\n');
				outBaseTokens[c] = "%pb_ao_tb_" + cs;
				outSpecTokens[c] = "%pb_ao_ts_" + cs;
			} else {
				optCode.append(ind).append(outRgbTokens[c]).append(" = fadd fast float %pb_ao_base_").append(cs).append(", %pb_ao_spec_").append(cs).push_back('\n');
				outBaseTokens[c] = "%pb_ao_base_" + cs;
				outSpecTokens[c] = "%pb_ao_spec_" + cs;
			}
		}
		edits.push_back({ fnLines[insertAfterLineIdx].lineEnd, fnLines[insertAfterLineIdx].lineEnd, editSeq++, std::move(optCode) });

		// 8. Optional generic cel-shadow ramp softening (best-effort when cel_base/cel_ndl is set).
		// Anchors on the canonical toon ramp +/-1/3 offsets: fadd %SHADE, 0x3FD554C980000000 / 0xBFD554C980000000.
		std::string celNdlToken;
		std::string celRawNdlToken;
		size_t celNdlBlockId = 0;
		size_t celNdlDefLine = SIZE_MAX;
		bool hasCelNdl = false;
		if (hasPostMaskOps) {
			std::string shadeSsa;
			size_t shadeDefLine = SIZE_MAX;
			for (size_t i = 0; i + 1 < fnLines.size(); ++i) {
				std::string dstA, opA1, opA2, dstB, opB1, opB2;
				if (!TryParseBinaryFloatOpLine(fnLines[i].raw, "fadd", dstA, opA1, opA2))
					continue;
				if (opA2 != "0x3FD554C980000000" && opA1 != "0x3FD554C980000000")
					continue;
				const std::string cand = (opA2 == "0x3FD554C980000000") ? opA1 : opA2;
				if (cand.empty() || cand[0] != '%')
					continue;
				if (!TryParseBinaryFloatOpLine(fnLines[i + 1].raw, "fadd", dstB, opB1, opB2))
					continue;
				if ((opB1 == cand && opB2 == "0xBFD554C980000000") ||
					(opB2 == cand && opB1 == "0xBFD554C980000000")) {
					shadeSsa = cand;
					break;
				}
			}
			if (!shadeSsa.empty()) {
				for (size_t i = 0; i < fnLines.size(); ++i) {
					std::string defName;
					if (TryParseSsaDefName(fnLines[i].raw, defName) && defName == shadeSsa) {
						shadeDefLine = i;
						break;
					}
				}
			}
			if (shadeDefLine != SIZE_MAX) {
				const size_t shadeBlockId = fnLines[shadeDefLine].blockId;
				const bool domOk = BlockDominates(cfgSuccs, diffInfo.sampleBlockId, shadeBlockId) &&
					(shadeBlockId != diffInfo.sampleBlockId || insertAfterLineIdx < shadeDefLine);
				if (domOk) {
					// Trace up within the same block for N·L = @dx.op.dot3.f32.
					std::string ndlSrc;
					const size_t scanBack = (shadeDefLine > 24) ? (shadeDefLine - 24) : 0;
					for (size_t k = shadeDefLine; k > scanBack; --k) {
						const size_t j = k - 1;
						if (fnLines[j].blockId != shadeBlockId)
							break;
						if (fnLines[j].raw.find("@dx.op.dot3.f32(") != std::string::npos) {
							std::string dotDef;
							if (TryParseSsaDefName(fnLines[j].raw, dotDef)) {
								ndlSrc = dotDef;
								break;
							}
						}
					}
					const std::string &cInd = fnLines[shadeDefLine].indent;
					std::string celCode;
					if (!ndlSrc.empty()) {
						celCode.append(cInd).append("%pb_cs_ndl = call float @dx.op.unary.f32(i32 7, float ").append(ndlSrc).append(")\n");
						celNdlToken = "%pb_cs_ndl";
						celRawNdlToken = ndlSrc;
						celNdlBlockId = shadeBlockId;
						celNdlDefLine = shadeDefLine;
						hasCelNdl = true;
					}
					if (basis.celSoften) {
						const std::string ndlExpr = hasCelNdl ? celNdlToken : std::string("5.000000e-01");
						celCode.append(cInd).append("%pb_cs_t0 = fmul fast float ").append(ndlExpr).append(", ")
							.append(FormatLlvmFloatExact(basis.celNdl)).push_back('\n');
						celCode.append(cInd).append("%pb_cs_tgt = fadd fast float %pb_cs_t0, ")
							.append(FormatLlvmFloatExact(basis.celBase)).push_back('\n');
						celCode.append(cInd).append("%pb_cs_d = fsub fast float %pb_cs_tgt, ").append(shadeSsa).push_back('\n');
						celCode.append(cInd).append("%pb_cs_dm = fmul fast float %pb_cs_d, %pb_ao_mask\n");
						celCode.append(cInd).append("%pb_cs_out = fadd fast float %pb_cs_dm, ").append(shadeSsa).push_back('\n');
						for (size_t u = shadeDefLine + 1; u < fnLines.size(); ++u) {
							if (!BlockDominates(cfgSuccs, shadeBlockId, fnLines[u].blockId))
								continue;
							if (LineUsesSsaToken(fnLines[u].raw, shadeSsa)) {
								auto [it, inserted] = rewrittenUseLines.try_emplace(u, fnLines[u].raw);
								replaceExactSsaOnUseLine(it->second, shadeSsa, "%pb_cs_out");
							}
						}
					}
					if (!celCode.empty()) {
						edits.push_back({ fnLines[shadeDefLine].lineEnd, fnLines[shadeDefLine].lineEnd, editSeq++, std::move(celCode) });
					}
				}
			}
		}

		// 9. Optional generic post-gamma albedo paint blend (best-effort when paint_blend > 0).
		// Anchors on canonical dielectric diffuse factor: %m96 = fmul %metal, 0.96; %invM = fsub 0.96, %m96; %d0..2 = fmul %P0..2, %invM.
		if (basis.paintBlend && basis.paintBlendWeight > 0.0f) {
			for (size_t i = 0; i + 4 < fnLines.size(); ++i) {
				std::string m96Dst, m96A, m96B;
				if (!TryParseBinaryFloatOpLine(fnLines[i].raw, "fmul", m96Dst, m96A, m96B))
					continue;
				if (m96B != "0x3FEEB851E0000000" && m96A != "0x3FEEB851E0000000")
					continue;
				std::string invDst, invA, invB;
				if (!TryParseBinaryFloatOpLine(fnLines[i + 1].raw, "fsub", invDst, invA, invB))
					continue;
				if (invA != "0x3FEEB851E0000000" || invB != m96Dst)
					continue;
				const size_t paintBlockId = fnLines[i].blockId;
				const bool domOk = BlockDominates(cfgSuccs, diffInfo.sampleBlockId, paintBlockId) &&
					(paintBlockId != diffInfo.sampleBlockId || insertAfterLineIdx < i);
				if (!domOk)
					break;
				std::array<std::string, 3> paintRgb{};
				int foundCh = 0;
				const size_t scanEnd = (std::min)(fnLines.size(), i + 10);
				for (size_t j = i + 2; j < scanEnd && foundCh < 3; ++j) {
					if (fnLines[j].blockId != paintBlockId)
						break;
					std::string dDst, dA, dB;
					if (!TryParseBinaryFloatOpLine(fnLines[j].raw, "fmul", dDst, dA, dB))
						continue;
					if (dB == invDst && !dA.empty() && dA[0] == '%') {
						paintRgb[foundCh++] = dA;
					} else if (dA == invDst && !dB.empty() && dB[0] == '%') {
						paintRgb[foundCh++] = dB;
					}
				}
				if (foundCh == 3 &&
					paintRgb[0] != paintRgb[1] && paintRgb[1] != paintRgb[2] && paintRgb[0] != paintRgb[2]) {
					const bool ndlDom = hasCelNdl && BlockDominates(cfgSuccs, celNdlBlockId, paintBlockId) &&
						(celNdlBlockId != paintBlockId || celNdlDefLine < i);
					const std::string ndlExpr = ndlDom ? celNdlToken : std::string("5.000000e-01");
					const std::string &pInd = fnLines[i].indent;
					std::string ptCode;
					ptCode.append(pInd).append("%pb_pt_s0 = fmul fast float ").append(ndlExpr).append(", ")
						.append(FormatLlvmFloatExact(basis.paintNdl)).push_back('\n');
					ptCode.append(pInd).append("%pb_pt_s = fadd fast float %pb_pt_s0, ")
						.append(FormatLlvmFloatExact(basis.paintBase)).push_back('\n');
					ptCode.append(pInd).append("%pb_pt_w = fmul fast float %pb_ao_mask, ")
						.append(FormatLlvmFloatExact(basis.paintBlendWeight)).push_back('\n');
					if (ndlDom && !celRawNdlToken.empty()) {
						// Real-time 3D directional sun modulation from unclamped N·L:
						// front sun-lit faces keep full oil specular contrast; back-lit shadow sides darken cleanly without fake glare.
						ptCode.append(pInd).append("%pb_pt_lb0 = fmul fast float ").append(celRawNdlToken).append(", ")
							.append(FormatLlvmFloatExact(0.25f)).push_back('\n');
						ptCode.append(pInd).append("%pb_pt_lb1 = fadd fast float %pb_pt_lb0, ")
							.append(FormatLlvmFloatExact(0.85f)).push_back('\n');
						ptCode.append(pInd).append("%pb_pt_lb2 = call float @dx.op.binary.f32(i32 35, float ")
							.append(FormatLlvmFloatExact(0.65f)).append(", float %pb_pt_lb1)\n");
						ptCode.append(pInd).append("%pb_pt_lb = call float @dx.op.binary.f32(i32 36, float ")
							.append(FormatLlvmFloatExact(1.05f)).append(", float %pb_pt_lb2)\n");
						ptCode.append(pInd).append("%pb_pt_ls0 = fmul fast float ").append(celRawNdlToken).append(", ")
							.append(FormatLlvmFloatExact(0.85f)).push_back('\n');
						ptCode.append(pInd).append("%pb_pt_ls1 = fadd fast float %pb_pt_ls0, ")
							.append(FormatLlvmFloatExact(0.45f)).push_back('\n');
						ptCode.append(pInd).append("%pb_pt_ls2 = call float @dx.op.binary.f32(i32 35, float ")
							.append(FormatLlvmFloatExact(0.15f)).append(", float %pb_pt_ls1)\n");
						ptCode.append(pInd).append("%pb_pt_ls = call float @dx.op.binary.f32(i32 36, float ")
							.append(FormatLlvmFloatExact(1.05f)).append(", float %pb_pt_ls2)\n");
					}
					const std::array<std::string, 3> ptOutTokens{ "%pb_pt_o_0", "%pb_pt_o_1", "%pb_pt_o_2" };
					for (int c = 0; c < 3; ++c) {
						const std::string cs = std::to_string(c);
						if (ndlDom && !celRawNdlToken.empty()) {
							ptCode.append(pInd).append("%pb_pt_bc_").append(cs).append(" = fmul fast float ")
								.append(outBaseTokens[c]).append(", %pb_pt_lb\n");
							ptCode.append(pInd).append("%pb_pt_sc_").append(cs).append(" = fmul fast float ")
								.append(outSpecTokens[c]).append(", %pb_pt_ls\n");
							ptCode.append(pInd).append("%pb_pt_col_").append(cs).append(" = fadd fast float %pb_pt_bc_")
								.append(cs).append(", %pb_pt_sc_").append(cs).push_back('\n');
							ptCode.append(pInd).append("%pb_pt_t_").append(cs).append(" = fmul fast float %pb_pt_col_")
								.append(cs).append(", %pb_pt_s\n");
						} else {
							ptCode.append(pInd).append("%pb_pt_t_").append(cs).append(" = fmul fast float ")
								.append(outRgbTokens[c]).append(", %pb_pt_s\n");
						}
						ptCode.append(pInd).append("%pb_pt_d_").append(cs).append(" = fsub fast float %pb_pt_t_")
							.append(cs).append(", ").append(paintRgb[c]).push_back('\n');
						ptCode.append(pInd).append("%pb_pt_m_").append(cs).append(" = fmul fast float %pb_pt_d_")
							.append(cs).append(", %pb_pt_w\n");
						ptCode.append(pInd).append(ptOutTokens[c]).append(" = fadd fast float %pb_pt_m_")
							.append(cs).append(", ").append(paintRgb[c]).push_back('\n');
					}
					// Insert immediately before %m96 (guaranteed after all phi nodes in paintBlockId).
					edits.push_back({ fnLines[i].lineStart, fnLines[i].lineStart, editSeq++, std::move(ptCode) });
					for (size_t u = i + 2; u < fnLines.size(); ++u) {
						if (!BlockDominates(cfgSuccs, paintBlockId, fnLines[u].blockId))
							continue;
						for (int c = 0; c < 3; ++c) {
							if (LineUsesSsaToken(fnLines[u].raw, paintRgb[c])) {
								auto [it, inserted] = rewrittenUseLines.try_emplace(u, fnLines[u].raw);
								replaceExactSsaOnUseLine(it->second, paintRgb[c], ptOutTokens[c]);
							}
						}
					}
				}
				break;
			}
		}

		// Commit all unique use-line rewrites from Steps 6, 8, and 9 in a single non-overlapping pass.
		for (auto &[uIdx, newLine] : rewrittenUseLines) {
			newLine.push_back('\n');
			edits.push_back({ fnLines[uIdx].lineStart, fnLines[uIdx].lineEnd, editSeq++, std::move(newLine) });
		}
		albedoNdvBasisPatched = true;
	}

	const bool hasStoreOutputWork = !loweredBodyLines.empty() ||
		epilogue.outR != "${in_r}" || epilogue.outG != "${in_g}" ||
		epilogue.outB != "${in_b}" || epilogue.outA != "${in_a}";

	size_t patchedBlocks = 0;

	for (const auto &[storeBlockId, grp] : blockStoreGroups) {
		if (!hasStoreOutputWork)
			break;
		std::array<const StoreOutputLine *, 4> byCol{ nullptr, nullptr, nullptr, nullptr };
		std::vector<const StoreOutputLine *> matchedLines;
		for (const auto &s : grp) {
			if (s.sigId == *targetSigId && s.col < 4) {
				byCol[s.col] = &s;
				matchedLines.push_back(&s);
			}
		}
		if (!byCol[0] || !byCol[1] || !byCol[2] || matchedLines.empty())
			continue;

		const size_t bIdx = patchedBlocks++;
		const std::string &indent = matchedLines.back()->indent;
		std::string inR = byCol[0]->valueToken;
		std::string inG = byCol[1]->valueToken;
		std::string inB = byCol[2]->valueToken;
		const std::string inA = byCol[3] ? byCol[3]->valueToken : std::string("1.000000e+00");

		std::string premulFactor;
		std::string blockCode;
		if (epilogue.space == DX12PsEpilogueColorSpace::AutoUnpremultiply) {
			std::string uR, uG, uB, factor;
			if (TryUnpremultiplyRgbTriplet(fmulDefs, inR, inG, inB, uR, uG, uB, factor)) {
				// If DXC `-O3` reassociated `(baseRgb * subScale) * outAlpha` into `baseRgb * (subScale * outAlpha)`,
				// unwrap `factor = fmul(subScale, inA)` so `premulFactor` is the true alpha `inA` and `inR..inB` keep `subScale`.
				const auto subIt = (byCol[3] && factor != inA) ? fmulDefs.find(factor) : fmulDefs.end();
				if (subIt != fmulDefs.end() && (subIt->second.opA == inA || subIt->second.opB == inA)) {
					const std::string &subScale = (subIt->second.opA == inA) ? subIt->second.opB : subIt->second.opA;
					const std::string urSsa = "%pb_ep_b" + std::to_string(bIdx) + "_unpr";
					const std::string ugSsa = "%pb_ep_b" + std::to_string(bIdx) + "_unpg";
					const std::string ubSsa = "%pb_ep_b" + std::to_string(bIdx) + "_unpb";
					blockCode.append(indent).append(urSsa).append(" = fmul fast float ").append(uR).append(", ").append(subScale).push_back('\n');
					blockCode.append(indent).append(ugSsa).append(" = fmul fast float ").append(uG).append(", ").append(subScale).push_back('\n');
					blockCode.append(indent).append(ubSsa).append(" = fmul fast float ").append(uB).append(", ").append(subScale).push_back('\n');
					inR = urSsa;
					inG = ugSsa;
					inB = ubSsa;
					premulFactor = inA;
				} else {
					inR = std::move(uR);
					inG = std::move(uG);
					inB = std::move(uB);
					premulFactor = std::move(factor);
				}
			}
		}

		std::unordered_map<uint32_t, std::array<std::string, 4>> activeTexTokens;
		for (uint32_t slot : requestedTexSlots) {
			const auto it = resolvedTexBySlot.find(slot);
			if (it != resolvedTexBySlot.end() && it->second.found &&
				BlockDominates(cfgSuccs, it->second.sampleBlockId, storeBlockId)) {
				activeTexTokens[slot] = it->second.rgbaTokens;
			} else {
				activeTexTokens[slot] = { "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
			}
		}

		const std::string &handleVar = entryIniHandle;

		for (const std::string &bodyLine : loweredBodyLines) {
			blockCode.append(indent)
				.append(ExpandEpilogueToken(bodyLine, bIdx, inR, inG, inB, inA, handleVar, activeTexTokens))
				.push_back('\n');
		}

		std::string finalR = ExpandEpilogueToken(epilogue.outR, bIdx, inR, inG, inB, inA, handleVar, activeTexTokens);
		std::string finalG = ExpandEpilogueToken(epilogue.outG, bIdx, inR, inG, inB, inA, handleVar, activeTexTokens);
		std::string finalB = ExpandEpilogueToken(epilogue.outB, bIdx, inR, inG, inB, inA, handleVar, activeTexTokens);
		const std::string finalA = ExpandEpilogueToken(epilogue.outA, bIdx, inR, inG, inB, inA, handleVar, activeTexTokens);

		if (!premulFactor.empty()) {
			const std::string pmR = "%pb_ep_b" + std::to_string(bIdx) + "_pmr";
			const std::string pmG = "%pb_ep_b" + std::to_string(bIdx) + "_pmg";
			const std::string pmB = "%pb_ep_b" + std::to_string(bIdx) + "_pmb";
			blockCode.append(indent).append(pmR).append(" = fmul fast float ").append(finalR).append(", ").append(premulFactor).push_back('\n');
			blockCode.append(indent).append(pmG).append(" = fmul fast float ").append(finalG).append(", ").append(premulFactor).push_back('\n');
			blockCode.append(indent).append(pmB).append(" = fmul fast float ").append(finalB).append(", ").append(premulFactor).push_back('\n');
			finalR = pmR;
			finalG = pmG;
			finalB = pmB;
		}

		const std::string sigStr = std::to_string(*targetSigId);
		blockCode.append(indent).append("call void @dx.op.storeOutput.f32(i32 5, i32 ").append(sigStr).append(", i32 0, i8 0, float ").append(finalR).append(")\n");
		blockCode.append(indent).append("call void @dx.op.storeOutput.f32(i32 5, i32 ").append(sigStr).append(", i32 0, i8 1, float ").append(finalG).append(")\n");
		blockCode.append(indent).append("call void @dx.op.storeOutput.f32(i32 5, i32 ").append(sigStr).append(", i32 0, i8 2, float ").append(finalB).append(")\n");
		if (byCol[3]) {
			blockCode.append(indent).append("call void @dx.op.storeOutput.f32(i32 5, i32 ").append(sigStr).append(", i32 0, i8 3, float ").append(finalA).append(")\n");
		}

		// Erase earlier storeOutput lines for targetSigId in this block, and replace the last one with blockCode.
		for (size_t i = 0; i + 1 < matchedLines.size(); ++i)
			edits.push_back({ matchedLines[i]->lineStart, matchedLines[i]->lineEnd, editSeq++, {} });
		edits.push_back({ matchedLines.back()->lineStart, matchedLines.back()->lineEnd, editSeq++, std::move(blockCode) });
	}

	if ((patchedBlocks == 0 && !albedoNdvBasisPatched && !midHookPatched) || edits.empty()) {
		diagnostics = "failed to locate RGB storeOutput triplet for target signature";
		return {};
	}

	std::sort(edits.begin(), edits.end(), [](const PendingTextEdit &a, const PendingTextEdit &b) {
		if (a.start != b.start)
			return a.start > b.start;
		if (a.end != b.end)
			return a.end > b.end; // replace [X, Y) before point-inserting at [X, X) so point insertion precedes replaced [X, Y)
		return a.order > b.order;
	});
	// Reject overlapping non-empty replacement spans before mutating listing.
	size_t minReplaceStart = listing.size();
	for (const auto &e : edits) {
		if (e.start > e.end || e.end > listing.size()) {
			diagnostics = "internal ps_epilogue edit range out of bounds";
			return {};
		}
		if (e.end > minReplaceStart && !(e.start == e.end && e.start == minReplaceStart)) {
			diagnostics = "conflicting overlapping ps_epilogue IR edits";
			return {};
		}
		if (e.start < minReplaceStart)
			minReplaceStart = e.start;
	}
	for (const auto &e : edits)
		listing.replace(e.start, e.end - e.start, e.replacement);

	if (!allDecls.empty()) {
		bool insertedResources = false;
		DX12InsertDxilDeclarations(listing, allDecls, dxilMinor, insertedResources);
	}
	if (needsIniParams) {
		if (!DX12InsertDxilIniParamsRootCbv(listing, dxilMinor)) {
			diagnostics = "failed to insert IniParams Root CBV metadata for ps_epilogue";
			return {};
		}
	}
	if (needsAuxSrvs) {
		DX12InsertDxilAuxSrvs(listing, dxilMinor, auxSrvCount);
	}

	return DX12AssembleDxilReplacement(originalPsDxil, listing, diagnostics, originalListing, iniReg);
}

bool DX12ApplyDxilPsEpilogueFile(
	std::span<const uint8_t> originalPsDxil, const std::wstring &epiloguePath,
	int configuredIniParamsRegister, std::vector<uint8_t> &outPatchedDxil,
	std::string &diagnostics)
{
	outPatchedDxil.clear();
	if (originalPsDxil.empty() || epiloguePath.empty()) {
		diagnostics = "empty original PS bytecode or ps_epilogue path";
		return false;
	}

	WIN32_FILE_ATTRIBUTE_DATA fad{};
	if (!GetFileAttributesExW(epiloguePath.c_str(), GetFileExInfoStandard, &fad)) {
		diagnostics = "ps_epilogue file not found";
		return false;
	}

	std::wstring lowerPath = epiloguePath;
	std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
		[](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });

	EpilogueCacheKey key{};
	key.origShaderHash = Fnv1a64(originalPsDxil);
	key.origShaderSize = originalPsDxil.size();
	key.lowerPath = std::move(lowerPath);
	key.fileSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
	key.lastWriteTicks = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
		fad.ftLastWriteTime.dwLowDateTime;
	key.iniParamsReg = configuredIniParamsRegister;

	const auto cacheNegative = [&](EpilogueCacheKey negKey) {
		std::lock_guard lock(gPsEpilogueCacheMutex);
		if (gPsEpilogueCache.size() >= kMaxPsEpilogueCacheEntries)
			gPsEpilogueCache.clear();
		gPsEpilogueCache[std::move(negKey)] = {};
	};

	const ParsedInlineSpecCacheKey specKey{ key.lowerPath, key.fileSize, key.lastWriteTicks };
	std::optional<DX12ParsedPsEpilogue> cachedInlineParsed;
	{
		std::lock_guard lock(gPsEpilogueCacheMutex);
		if (const auto specIt = gParsedInlineSpecCache.find(specKey); specIt != gParsedInlineSpecCache.end()) {
			bool allStampsFresh = !specIt->second.stageStamps.empty();
			for (const auto &st : specIt->second.stageStamps) {
				WIN32_FILE_ATTRIBUTE_DATA sfad{};
				if (!GetFileAttributesExW(st.fullPath.c_str(), GetFileExInfoStandard, &sfad)) {
					allStampsFresh = false;
					break;
				}
				const uint64_t sz = (static_cast<uint64_t>(sfad.nFileSizeHigh) << 32) | sfad.nFileSizeLow;
				const uint64_t mtime = (static_cast<uint64_t>(sfad.ftLastWriteTime.dwHighDateTime) << 32) |
					sfad.ftLastWriteTime.dwLowDateTime;
				if (sz != st.fileSize || mtime != st.lastWriteTicks) {
					allStampsFresh = false;
					break;
				}
			}
			if (allStampsFresh) {
				key.inlineBlobsHash = specIt->second.blobsHash;
				cachedInlineParsed = specIt->second.parsed;
			} else {
				gParsedInlineSpecCache.erase(specIt);
			}
		}
		const auto it = gPsEpilogueCache.find(key);
		if (it != gPsEpilogueCache.end()) {
			outPatchedDxil = it->second;
			if (outPatchedDxil.empty()) {
				diagnostics = "cached_epilogue_skip";
				return false;
			}
			return true;
		}
	}

	DX12ParsedPsEpilogue parsed;
	if (cachedInlineParsed.has_value()) {
		parsed = std::move(*cachedInlineParsed);
	} else {
		std::ifstream ifs(epiloguePath, std::ios::binary);
		if (!ifs) {
			diagnostics = "unable to open ps_epilogue file";
			return false;
		}
		std::string fileText((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

		if (!DX12ParseDxilPsEpilogue(fileText, parsed, diagnostics)) {
			cacheNegative(std::move(key));
			return false;
		}

		if (!parsed.inlineStages.empty()) {
			const std::filesystem::path baseDir = std::filesystem::path(epiloguePath).parent_path();
			uint64_t blobsHash = 14695981039346656037ull;
			const auto mixU64 = [&](uint64_t v) {
				blobsHash ^= v;
				blobsHash *= 1099511628211ull;
			};
			std::vector<CachedInlineStageFileStamp> stageStamps;
			stageStamps.reserve(parsed.inlineStages.size());
			for (auto &stage : parsed.inlineStages) {
				std::wstring wideRel;
				if (!stage.blobRelPath.empty()) {
					const int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, stage.blobRelPath.data(),
						static_cast<int>(stage.blobRelPath.size()), nullptr, 0);
					if (need <= 0) {
						diagnostics = "invalid UTF-8 stage blob path in PB_DXIL_INLINE_V2: " + stage.blobRelPath;
						return false;
					}
					wideRel.resize(static_cast<size_t>(need));
					MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, stage.blobRelPath.data(),
						static_cast<int>(stage.blobRelPath.size()), wideRel.data(), need);
				}
				const std::filesystem::path blobPath = baseDir / wideRel;
				const std::wstring blobPathW = blobPath.wstring();
				WIN32_FILE_ATTRIBUTE_DATA bfad{};
				if (!GetFileAttributesExW(blobPathW.c_str(), GetFileExInfoStandard, &bfad)) {
					diagnostics = "unable to open PB_DXIL_INLINE_V2 stage blob: " + stage.blobRelPath;
					return false;
				}
				std::ifstream bfs(blobPath, std::ios::binary);
				if (!bfs) {
					diagnostics = "unable to open PB_DXIL_INLINE_V2 stage blob: " + stage.blobRelPath;
					return false;
				}
				stage.dxilBytes.assign(
					(std::istreambuf_iterator<char>(bfs)),
					std::istreambuf_iterator<char>());
				if (stage.dxilBytes.empty()) {
					diagnostics = "empty PB_DXIL_INLINE_V2 stage blob: " + stage.blobRelPath;
					return false;
				}
				stageStamps.push_back({
					blobPathW,
					(static_cast<uint64_t>(bfad.nFileSizeHigh) << 32) | bfad.nFileSizeLow,
					(static_cast<uint64_t>(bfad.ftLastWriteTime.dwHighDateTime) << 32) | bfad.ftLastWriteTime.dwLowDateTime
				});
				mixU64(static_cast<uint64_t>(stage.kind));
				mixU64(stage.optional ? 1ull : 0ull);
				mixU64(static_cast<uint64_t>(stage.dxilBytes.size()));
				mixU64(Fnv1a64(stage.dxilBytes));
			}
			key.inlineBlobsHash = blobsHash;
			std::lock_guard lock(gPsEpilogueCacheMutex);
			if (gParsedInlineSpecCache.size() >= kMaxParsedInlineSpecCacheEntries)
				gParsedInlineSpecCache.clear();
			gParsedInlineSpecCache[specKey] = CachedParsedInlineSpec{ parsed, std::move(stageStamps), blobsHash };
			const auto it = gPsEpilogueCache.find(key);
			if (it != gPsEpilogueCache.end()) {
				outPatchedDxil = it->second;
				if (outPatchedDxil.empty()) {
					diagnostics = "cached_epilogue_skip";
					return false;
				}
				return true;
			}
		}
	}

	const auto blob = DX12ApplyDxilPsEpilogueFromSpec(originalPsDxil, parsed, key.iniParamsReg, diagnostics);
	if (!blob || !blob->GetBufferSize()) {
		cacheNegative(std::move(key));
		return false;
	}

	const auto *ptr = static_cast<const uint8_t *>(blob->GetBufferPointer());
	outPatchedDxil.assign(ptr, ptr + blob->GetBufferSize());

	{
		std::lock_guard lock(gPsEpilogueCacheMutex);
		if (gPsEpilogueCache.size() >= kMaxPsEpilogueCacheEntries)
			gPsEpilogueCache.clear();
		gPsEpilogueCache[std::move(key)] = outPatchedDxil;
	}
	return true;
}

void DX12ClearDxilPsEpilogueCache()
{
	std::lock_guard lock(gPsEpilogueCacheMutex);
	gPsEpilogueCache.clear();
	gParsedInlineSpecCache.clear();
}

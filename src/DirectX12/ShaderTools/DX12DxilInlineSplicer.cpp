#include "DX12DxilInlineSplicer.h"
#include "DX12DxilDisassembly.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <queue>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {

std::string_view Trim(std::string_view s) noexcept
{
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
		s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
		s.remove_suffix(1);
	return s;
}

bool IsIdentChar(char c) noexcept
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		(c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
}

std::string SanitizeIdent(std::string_view raw)
{
	std::string out;
	out.reserve(raw.size());
	for (char c : raw) {
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
			out.push_back(c);
		else
			out.push_back('_');
	}
	if (out.empty())
		out = "x";
	return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept
{
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); ++i) {
		if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
			return false;
	}
	return true;
}

bool ContainsIgnoreCase(std::string_view hay, std::string_view needle) noexcept
{
	if (needle.empty())
		return true;
	if (hay.size() < needle.size())
		return false;
	for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
		if (EqualsIgnoreCase(hay.substr(i, needle.size()), needle))
			return true;
	}
	return false;
}

bool ParseUint32(std::string_view s, uint32_t &out) noexcept
{
	s = Trim(s);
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

std::string ExtractIndent(std::string_view raw)
{
	size_t i = 0;
	while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t'))
		++i;
	return i > 0 ? std::string(raw.substr(0, i)) : std::string("  ");
}

std::string StripInlineComment(std::string_view line)
{
	bool inQuotes = false;
	for (size_t i = 0; i < line.size(); ++i) {
		if (line[i] == '"' && (i == 0 || line[i - 1] != '\\'))
			inQuotes = !inQuotes;
		else if (!inQuotes && line[i] == ';')
			return std::string(Trim(line.substr(0, i)));
	}
	return std::string(Trim(line));
}

bool TryParseSsaAssign(std::string_view raw, std::string_view &outLhs, std::string_view &outRhs) noexcept
{
	const size_t semi = raw.find(';');
	if (semi != std::string_view::npos)
		raw = raw.substr(0, semi);
	raw = Trim(raw);
	if (!raw.starts_with('%'))
		return false;
	const size_t eq = raw.find('=');
	if (eq == std::string_view::npos)
		return false;
	outLhs = Trim(raw.substr(0, eq));
	outRhs = Trim(raw.substr(eq + 1));
	return !outLhs.empty() && !outRhs.empty();
}

bool TryParseBlockHeader(std::string_view raw, std::string &outLabel)
{
	const std::string_view trimmed = Trim(raw);
	if (trimmed.empty())
		return false;
	static constexpr std::string_view kCommentLabel = "; <label>:";
	if (trimmed.starts_with(kCommentLabel)) {
		std::string_view rest = trimmed.substr(kCommentLabel.size());
		size_t len = 0;
		while (len < rest.size() && IsIdentChar(rest[len]))
			++len;
		if (len > 0) {
			outLabel.assign(rest.substr(0, len));
			return true;
		}
	}
	if (trimmed.front() == ';')
		return false;
	const size_t colon = trimmed.find(':');
	if (colon != std::string_view::npos && colon > 0) {
		const std::string_view head = trimmed.substr(0, colon);
		if (head.find(' ') == std::string_view::npos &&
			head.find('=') == std::string_view::npos &&
			head.find('\t') == std::string_view::npos) {
			outLabel.assign(head);
			return true;
		}
	}
	return false;
}

bool TryParseBinaryFloatOp(std::string_view rhs, std::string_view opName,
	std::string &outA, std::string &outB)
{
	if (!rhs.starts_with(opName) || rhs.size() <= opName.size() ||
		(rhs[opName.size()] != ' ' && rhs[opName.size()] != '\t'))
		return false;
	const size_t fp = rhs.find("float ");
	if (fp == std::string_view::npos)
		return false;
	std::string_view ops = Trim(rhs.substr(fp + 6));
	const size_t semi = ops.find(';');
	if (semi != std::string_view::npos)
		ops = Trim(ops.substr(0, semi));
	const size_t c = ops.find(',');
	if (c == std::string_view::npos)
		return false;
	std::string_view a = Trim(ops.substr(0, c));
	std::string_view rest = Trim(ops.substr(c + 1));
	const size_t mc = rest.find(',');
	std::string_view b = mc == std::string_view::npos ? rest : Trim(rest.substr(0, mc));
	if (a.empty() || b.empty())
		return false;
	outA.assign(a);
	outB.assign(b);
	return true;
}

bool TryParseSelectFloat(std::string_view rhs, std::string &outCond, std::string &outT, std::string &outF)
{
	if (!rhs.starts_with("select i1 "))
		return false;
	std::string_view rest = Trim(rhs.substr(10));
	const size_t c0 = rest.find(',');
	if (c0 == std::string_view::npos)
		return false;
	outCond.assign(Trim(rest.substr(0, c0)));
	rest = Trim(rest.substr(c0 + 1));
	if (!rest.starts_with("float "))
		return false;
	rest = Trim(rest.substr(6));
	const size_t c1 = rest.find(',');
	if (c1 == std::string_view::npos)
		return false;
	outT.assign(Trim(rest.substr(0, c1)));
	rest = Trim(rest.substr(c1 + 1));
	if (!rest.starts_with("float "))
		return false;
	rest = Trim(rest.substr(6));
	const size_t mc = rest.find(',');
	outF.assign(Trim(mc == std::string_view::npos ? rest : rest.substr(0, mc)));
	return !outCond.empty() && !outT.empty() && !outF.empty();
}

bool TryParseExtractValue(std::string_view rhs, std::string_view prefix, std::string &outSrc, uint32_t &outIdx)
{
	if (!rhs.starts_with(prefix))
		return false;
	std::string_view rest = Trim(rhs.substr(prefix.size()));
	const size_t c = rest.find(',');
	if (c == std::string_view::npos)
		return false;
	outSrc.assign(Trim(rest.substr(0, c)));
	std::string_view idxPart = Trim(rest.substr(c + 1));
	const size_t mc = idxPart.find(',');
	if (mc != std::string_view::npos)
		idxPart = Trim(idxPart.substr(0, mc));
	return !outSrc.empty() && ParseUint32(idxPart, outIdx);
}

bool TryParseDot3Call(std::string_view rhs, std::array<std::string, 3> &outA, std::array<std::string, 3> &outB)
{
	static constexpr std::string_view kPrefix = "call float @dx.op.dot3.f32(";
	if (!rhs.starts_with(kPrefix))
		return false;
	std::string_view args = rhs.substr(kPrefix.size());
	const size_t rp = args.find(')');
	if (rp == std::string_view::npos)
		return false;
	args = args.substr(0, rp);
	std::array<std::string_view, 7> parts{};
	for (size_t i = 0; i < 7; ++i) {
		const size_t c = args.find(',');
		if (i < 6) {
			if (c == std::string_view::npos)
				return false;
			parts[i] = Trim(args.substr(0, c));
			args.remove_prefix(c + 1);
		} else {
			parts[i] = Trim(args);
		}
	}
	if (parts[0] != "i32 55")
		return false;
	for (size_t k = 0; k < 3; ++k) {
		if (!parts[1 + k].starts_with("float ") || !parts[4 + k].starts_with("float "))
			return false;
		outA[k].assign(Trim(parts[1 + k].substr(6)));
		outB[k].assign(Trim(parts[4 + k].substr(6)));
	}
	return true;
}

bool TryParseLoadInputF32(std::string_view rhs, uint32_t &outSigId, uint32_t &outRow, uint32_t &outCol)
{
	static constexpr std::string_view kPrefix = "call float @dx.op.loadInput.f32(";
	if (!rhs.starts_with(kPrefix))
		return false;
	std::string_view args = rhs.substr(kPrefix.size());
	const size_t rp = args.find(')');
	if (rp == std::string_view::npos)
		return false;
	args = args.substr(0, rp);
	std::array<std::string_view, 5> parts{};
	for (size_t i = 0; i < 5; ++i) {
		const size_t c = args.find(',');
		if (i < 4) {
			if (c == std::string_view::npos)
				return false;
			parts[i] = Trim(args.substr(0, c));
			args.remove_prefix(c + 1);
		} else {
			parts[i] = Trim(args);
		}
	}
	uint32_t op = 0;
	return parts[0].starts_with("i32 ") && parts[1].starts_with("i32 ") &&
		parts[2].starts_with("i32 ") && parts[3].starts_with("i8 ") &&
		ParseUint32(parts[0].substr(4), op) && op == 4u &&
		ParseUint32(parts[1].substr(4), outSigId) &&
		ParseUint32(parts[2].substr(4), outRow) &&
		ParseUint32(parts[3].substr(3), outCol);
}

struct ParsedStoreOutput {
	uint32_t sigId = 0;
	uint32_t row = 0;
	uint32_t col = 0;
	std::string valueToken;
	size_t valStartInLine = 0;
	size_t valLenInLine = 0;
};

bool TryParseStoreOutputF32(std::string_view raw, ParsedStoreOutput &out)
{
	static constexpr std::string_view kCall = "call void @dx.op.storeOutput.f32(";
	const size_t callPos = raw.find(kCall);
	if (callPos == std::string_view::npos)
		return false;
	for (size_t i = 0; i < callPos; ++i) {
		if (raw[i] != ' ' && raw[i] != '\t')
			return false;
	}
	const size_t argsStart = callPos + kCall.size();
	const size_t rp = raw.find(')', argsStart);
	if (rp == std::string_view::npos)
		return false;
	std::string_view args = raw.substr(argsStart, rp - argsStart);
	std::array<std::string_view, 5> parts{};
	size_t lastArgOffset = 0;
	size_t running = 0;
	for (size_t k = 0; k < 5; ++k) {
		const size_t c = args.find(',', running);
		if (k < 4) {
			if (c == std::string_view::npos)
				return false;
			parts[k] = Trim(args.substr(running, c - running));
			running = c + 1;
		} else {
			lastArgOffset = running;
			parts[k] = Trim(args.substr(running));
		}
	}
	uint32_t op = 0;
	if (!parts[0].starts_with("i32 ") || !parts[1].starts_with("i32 ") ||
		!parts[2].starts_with("i32 ") || !parts[3].starts_with("i8 ") ||
		!parts[4].starts_with("float ") ||
		!ParseUint32(parts[0].substr(4), op) || op != 5u ||
		!ParseUint32(parts[1].substr(4), out.sigId) ||
		!ParseUint32(parts[2].substr(4), out.row) ||
		!ParseUint32(parts[3].substr(3), out.col) || out.col > 3u)
		return false;

	const size_t flPos = raw.find("float ", argsStart + lastArgOffset);
	if (flPos == std::string_view::npos || flPos >= rp)
		return false;
	size_t vStart = flPos + 6;
	while (vStart < rp && (raw[vStart] == ' ' || raw[vStart] == '\t'))
		++vStart;
	size_t vEnd = rp;
	while (vEnd > vStart && (raw[vEnd - 1] == ' ' || raw[vEnd - 1] == '\t'))
		--vEnd;
	if (vEnd <= vStart)
		return false;
	out.valueToken.assign(raw.substr(vStart, vEnd - vStart));
	out.valStartInLine = vStart;
	out.valLenInLine = vEnd - vStart;
	return true;
}

bool TryParseCreateHandle(std::string_view rhs, uint32_t &outClass, uint32_t &outRangeId, uint32_t &outIndex)
{
	static constexpr std::string_view kCh = "call %dx.types.Handle @dx.op.createHandle(";
	if (!rhs.starts_with(kCh))
		return false;
	std::string_view args = rhs.substr(kCh.size());
	const size_t rp = args.find(')');
	if (rp == std::string_view::npos)
		return false;
	args = args.substr(0, rp);
	std::array<std::string_view, 5> parts{};
	for (size_t i = 0; i < 5; ++i) {
		const size_t c = args.find(',');
		if (i < 4) {
			if (c == std::string_view::npos)
				return false;
			parts[i] = Trim(args.substr(0, c));
			args.remove_prefix(c + 1);
		} else {
			parts[i] = Trim(args);
		}
	}
	uint32_t op = 0;
	return parts[0].starts_with("i32 ") && parts[1].starts_with("i8 ") &&
		parts[2].starts_with("i32 ") && parts[3].starts_with("i32 ") &&
		ParseUint32(parts[0].substr(4), op) && op == 57u &&
		ParseUint32(parts[1].substr(3), outClass) &&
		ParseUint32(parts[2].substr(4), outRangeId) &&
		ParseUint32(parts[3].substr(4), outIndex);
}

bool TryParseCreateHandleFromBinding(std::string_view rhs, uint32_t &outClass, uint32_t &outSpace,
	uint32_t &outLower, uint32_t &outIndex)
{
	static constexpr std::string_view kChb = "call %dx.types.Handle @dx.op.createHandleFromBinding(";
	if (!rhs.starts_with(kChb))
		return false;
	const size_t lb = rhs.find('{');
	const size_t rb = rhs.find('}', lb == std::string_view::npos ? 0 : lb);
	if (lb == std::string_view::npos || rb == std::string_view::npos)
		return false;
	std::string_view body = Trim(rhs.substr(lb + 1, rb - lb - 1));
	std::array<std::string_view, 4> bp{};
	for (size_t i = 0; i < 4; ++i) {
		const size_t c = body.find(',');
		if (i < 3) {
			if (c == std::string_view::npos)
				return false;
			bp[i] = Trim(body.substr(0, c));
			body.remove_prefix(c + 1);
		} else {
			bp[i] = Trim(body);
		}
	}
	if (!bp[0].starts_with("i32 ") || !bp[2].starts_with("i32 ") || !bp[3].starts_with("i8 "))
		return false;
	if (!ParseUint32(bp[0].substr(4), outLower) || !ParseUint32(bp[2].substr(4), outSpace) ||
		!ParseUint32(bp[3].substr(3), outClass))
		return false;
	std::string_view tail = Trim(rhs.substr(rb + 1));
	if (!tail.starts_with(','))
		return false;
	tail = Trim(tail.substr(1));
	const size_t c = tail.find(',');
	if (c == std::string_view::npos)
		return false;
	const std::string_view idxField = Trim(tail.substr(0, c));
	if (!idxField.starts_with("i32 "))
		return false;
	return ParseUint32(idxField.substr(4), outIndex);
}

bool TryParseAnnotateHandle(std::string_view rhs, std::string &outRawHandle)
{
	static constexpr std::string_view kAnn = "call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ";
	if (!rhs.starts_with(kAnn))
		return false;
	std::string_view rest = rhs.substr(kAnn.size());
	const size_t c = rest.find(',');
	if (c == std::string_view::npos)
		return false;
	outRawHandle.assign(Trim(rest.substr(0, c)));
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
	args = Trim(args.substr(c0 + 1));
	static constexpr std::string_view kHTy = "%dx.types.Handle ";
	if (!args.starts_with(kHTy))
		return false;
	args = args.substr(kHTy.size());
	const size_t c1 = args.find(',');
	if (c1 == std::string_view::npos)
		return false;
	return Trim(args.substr(0, c1)) == srvHandle;
}

// ============================================================================
// Metadata parser for !dx.resources and !dx.entryPoints signatures
// ============================================================================

struct ResEntry {
	uint32_t rangeId = 0;
	uint32_t space = 0;
	uint32_t lowerBound = 0;
	uint32_t rangeSize = 1;
};

struct SigEntry {
	uint32_t sigId = 0;
	std::string semantic;
	uint32_t semanticIndex = 0;
	uint32_t cols = 4;
};

struct ModuleMetadata {
	std::string entryFnName;
	std::vector<ResEntry> srvs;
	std::vector<ResEntry> cbvs;
	std::vector<ResEntry> samplers;
	std::vector<SigEntry> inputs;
	std::vector<SigEntry> outputs;
};

std::vector<std::string_view> SplitTopLevelTuple(std::string_view body)
{
	std::vector<std::string_view> items;
	int braceDepth = 0;
	int parenDepth = 0;
	bool inQuotes = false;
	size_t start = 0;
	for (size_t i = 0; i < body.size(); ++i) {
		const char c = body[i];
		if (c == '"' && (i == 0 || body[i - 1] != '\\')) {
			inQuotes = !inQuotes;
		} else if (!inQuotes) {
			if (c == '{') ++braceDepth;
			else if (c == '}') --braceDepth;
			else if (c == '(') ++parenDepth;
			else if (c == ')') --parenDepth;
			else if (c == ',' && braceDepth == 0 && parenDepth == 0) {
				items.push_back(Trim(body.substr(start, i - start)));
				start = i + 1;
			}
		}
	}
	const auto tail = Trim(body.substr(start));
	if (!tail.empty())
		items.push_back(tail);
	return items;
}

bool TryParseMetaRef(std::string_view tok, uint32_t &outId) noexcept
{
	tok = Trim(tok);
	if (!tok.starts_with('!'))
		return false;
	return ParseUint32(tok.substr(1), outId);
}

bool TryParseMetaI32(std::string_view tok, uint32_t &outVal) noexcept
{
	tok = Trim(tok);
	if (tok.starts_with("i32 "))
		return ParseUint32(tok.substr(4), outVal);
	if (tok.starts_with("i8 "))
		return ParseUint32(tok.substr(3), outVal);
	return false;
}

bool TryParseMetaString(std::string_view tok, std::string &out)
{
	tok = Trim(tok);
	if (tok.size() >= 3 && tok[0] == '!' && tok[1] == '"' && tok.back() == '"') {
		out.assign(tok.substr(2, tok.size() - 3));
		return true;
	}
	return false;
}

ModuleMetadata ParseModuleMetadata(std::string_view listing)
{
	ModuleMetadata md{};
	std::unordered_map<uint32_t, std::string_view> nodes;
	std::unordered_map<std::string_view, uint32_t> namedRoot;

	size_t cur = 0;
	while (cur < listing.size()) {
		const size_t nl = listing.find('\n', cur);
		std::string_view line = listing.substr(cur, (nl == std::string_view::npos ? listing.size() : nl) - cur);
		cur = (nl == std::string_view::npos) ? listing.size() : nl + 1;
		line = Trim(line);
		if (line.empty() || line.front() != '!')
			continue;
		const size_t eq = line.find('=');
		if (eq == std::string_view::npos)
			continue;
		std::string_view lhs = Trim(line.substr(0, eq));
		std::string_view rhs = Trim(line.substr(eq + 1));
		if (rhs.starts_with("distinct "))
			rhs = Trim(rhs.substr(9));
		if (!rhs.starts_with("!{") || !rhs.ends_with('}'))
			continue;
		const std::string_view body = rhs.substr(2, rhs.size() - 3);
		uint32_t nodeId = 0;
		if (TryParseMetaRef(lhs, nodeId)) {
			nodes[nodeId] = body;
		} else {
			const auto items = SplitTopLevelTuple(body);
			if (!items.empty() && TryParseMetaRef(items[0], nodeId))
				namedRoot[lhs] = nodeId;
		}
	}

	const auto parseResList = [&](std::string_view listTok, std::vector<ResEntry> &dst) {
		uint32_t listId = 0;
		if (!TryParseMetaRef(listTok, listId))
			return;
		const auto lIt = nodes.find(listId);
		if (lIt == nodes.end())
			return;
		for (std::string_view elemTok : SplitTopLevelTuple(lIt->second)) {
			uint32_t eId = 0;
			if (!TryParseMetaRef(elemTok, eId))
				continue;
			const auto eIt = nodes.find(eId);
			if (eIt == nodes.end())
				continue;
			const auto fields = SplitTopLevelTuple(eIt->second);
			if (fields.size() < 6)
				continue;
			ResEntry re{};
			if (TryParseMetaI32(fields[0], re.rangeId) &&
				TryParseMetaI32(fields[3], re.space) &&
				TryParseMetaI32(fields[4], re.lowerBound) &&
				TryParseMetaI32(fields[5], re.rangeSize)) {
				dst.push_back(re);
			}
		}
	};

	if (const auto rIt = namedRoot.find("!dx.resources"); rIt != namedRoot.end()) {
		if (const auto rn = nodes.find(rIt->second); rn != nodes.end()) {
			const auto cats = SplitTopLevelTuple(rn->second);
			if (cats.size() >= 4) {
				parseResList(cats[0], md.srvs);
				parseResList(cats[2], md.cbvs);
				parseResList(cats[3], md.samplers);
			}
		}
	}

	const auto parseSigList = [&](std::string_view listTok, std::vector<SigEntry> &dst) {
		uint32_t listId = 0;
		if (!TryParseMetaRef(listTok, listId))
			return;
		const auto lIt = nodes.find(listId);
		if (lIt == nodes.end())
			return;
		for (std::string_view elemTok : SplitTopLevelTuple(lIt->second)) {
			uint32_t eId = 0;
			if (!TryParseMetaRef(elemTok, eId))
				continue;
			const auto eIt = nodes.find(eId);
			if (eIt == nodes.end())
				continue;
			const auto fields = SplitTopLevelTuple(eIt->second);
			if (fields.size() < 8)
				continue;
			SigEntry se{};
			if (!TryParseMetaI32(fields[0], se.sigId) || !TryParseMetaString(fields[1], se.semantic))
				continue;
			uint32_t idxListId = 0;
			if (TryParseMetaRef(fields[4], idxListId)) {
				if (const auto idxIt = nodes.find(idxListId); idxIt != nodes.end()) {
					const auto idxFields = SplitTopLevelTuple(idxIt->second);
					if (!idxFields.empty())
						TryParseMetaI32(idxFields[0], se.semanticIndex);
				}
			}
			TryParseMetaI32(fields[7], se.cols);
			dst.push_back(std::move(se));
		}
	};

	if (const auto epIt = namedRoot.find("!dx.entryPoints"); epIt != namedRoot.end()) {
		if (const auto epNode = nodes.find(epIt->second); epNode != nodes.end()) {
			const auto fields = SplitTopLevelTuple(epNode->second);
			if (fields.size() >= 3) {
				TryParseMetaString(fields[1], md.entryFnName);
				uint32_t sigRootId = 0;
				if (TryParseMetaRef(fields[2], sigRootId)) {
					if (const auto sr = nodes.find(sigRootId); sr != nodes.end()) {
						const auto sCats = SplitTopLevelTuple(sr->second);
						if (sCats.size() >= 2) {
							parseSigList(sCats[0], md.inputs);
							parseSigList(sCats[1], md.outputs);
						}
					}
				}
			}
		}
	}
	return md;
}

std::optional<uint32_t> FindSigId(const std::vector<SigEntry> &list, std::string_view semantic, uint32_t semIdx, uint32_t *outCols = nullptr)
{
	for (const auto &e : list) {
		if (EqualsIgnoreCase(e.semantic, semantic) && e.semanticIndex == semIdx) {
			if (outCols) *outCols = e.cols;
			return e.sigId;
		}
	}
	return std::nullopt;
}

std::optional<uint32_t> FindSamplerRangeId(const ModuleMetadata &md, uint32_t space, uint32_t lowerBound)
{
	for (const auto &s : md.samplers) {
		if (s.space == space && s.lowerBound <= lowerBound && lowerBound < s.lowerBound + s.rangeSize)
			return s.rangeId;
	}
	return std::nullopt;
}

// ============================================================================
// CFG & token rewrite helpers
// ============================================================================

struct FnLine {
	size_t blockId = 0;
	std::string raw;
	std::string indent;
	bool isPhi = false;
	bool isLabelLine = false;
};

void CollectBranchTargets(std::string_view trimmed, std::vector<std::string> &outTargets)
{
	const size_t semi = trimmed.find(';');
	if (semi != std::string_view::npos)
		trimmed = Trim(trimmed.substr(0, semi));
	if (!trimmed.starts_with("br ") && !trimmed.starts_with("switch "))
		return;
	static constexpr std::string_view kLabelKw = "label %";
	size_t pos = 0;
	while ((pos = trimmed.find(kLabelKw, pos)) != std::string_view::npos) {
		pos += kLabelKw.size();
		size_t len = 0;
		while (pos + len < trimmed.size() && IsIdentChar(trimmed[pos + len]))
			++len;
		if (len > 0)
			outTargets.emplace_back(trimmed.substr(pos, len));
		pos += len;
	}
}

bool BlockDominates(const std::vector<std::vector<size_t>> &succs, size_t domBlock, size_t targetBlock)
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
			return false;
		for (size_t v : succs[u]) {
			if (v < succs.size() && v != domBlock && !visited[v]) {
				visited[v] = 1;
				q.push(v);
			}
		}
	}
	return true;
}

bool LineUsesSsaToken(std::string_view line, std::string_view token)
{
	if (token.empty() || token.front() != '%')
		return false;
	const size_t semi = line.find(';');
	const size_t eq = line.find('=');
	size_t searchStart = (eq != std::string_view::npos && (semi == std::string_view::npos || eq < semi)) ? (eq + 1) : 0;
	const size_t limit = (semi == std::string_view::npos) ? line.size() : semi;
	const bool isPhi = (eq != std::string_view::npos) && Trim(line.substr(eq + 1, limit - eq - 1)).starts_with("phi ");
	size_t pos = searchStart;
	while (pos < limit && (pos = line.find(token, pos)) != std::string_view::npos && pos < limit) {
		const size_t after = pos + token.size();
		const bool beforeOk = (pos == searchStart) || !IsIdentChar(line[pos - 1]);
		const bool afterOk = (after >= limit) || !IsIdentChar(line[after]);
		if (beforeOk && afterOk) {
			bool isLabelRef = false;
			if (pos >= 6 && line.substr(pos - 6, 6) == "label ")
				isLabelRef = true;
			if (isPhi) {
				// Inside phi "[ <val>, %<predLabel> ]", skip predecessor label token
				size_t p = pos;
				while (p > searchStart && (line[p - 1] == ' ' || line[p - 1] == '\t')) --p;
				if (p > searchStart && line[p - 1] == ',')
					isLabelRef = true;
			}
			if (!isLabelRef)
				return true;
		}
		pos = after;
	}
	return false;
}

void ReplaceSsaUseOnLine(std::string &line, std::string_view from, std::string_view to)
{
	if (from.empty() || from == to)
		return;
	const size_t semi = line.find(';');
	const size_t eq = line.find('=');
	size_t searchStart = (eq != std::string::npos && (semi == std::string::npos || eq < semi)) ? (eq + 1) : 0;
	size_t limit = (semi == std::string::npos) ? line.size() : semi;
	const bool isPhi = (eq != std::string::npos) && Trim(std::string_view(line).substr(eq + 1, limit - eq - 1)).starts_with("phi ");
	size_t pos = searchStart;
	while (pos < limit && (pos = line.find(from, pos)) != std::string::npos && pos < limit) {
		const size_t after = pos + from.size();
		const bool beforeOk = (pos == searchStart) || !IsIdentChar(line[pos - 1]);
		const bool afterOk = (after >= limit) || !IsIdentChar(line[after]);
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
}

void ReplacePhiIncomingValueForPred(
	std::string &line, std::string_view predLabel, std::string_view fromVal, std::string_view toVal)
{
	if (predLabel.empty() || fromVal.empty() || fromVal == toVal)
		return;
	const size_t semi = line.find(';');
	size_t limit = (semi == std::string::npos) ? line.size() : semi;
	const std::string predTok = "%" + std::string(predLabel);
	size_t pos = 0;
	while (pos < limit) {
		const size_t lb = line.find('[', pos);
		if (lb == std::string::npos || lb >= limit)
			break;
		const size_t rb = line.find(']', lb + 1);
		if (rb == std::string::npos || rb >= limit)
			break;
		const size_t comma = line.find(',', lb + 1);
		if (comma != std::string::npos && comma < rb) {
			const std::string_view predPart = Trim(std::string_view(line).substr(comma + 1, rb - comma - 1));
			if (predPart == predTok) {
				size_t vs = lb + 1;
				while (vs < comma && (line[vs] == ' ' || line[vs] == '\t')) ++vs;
				size_t ve = comma;
				while (ve > vs && (line[ve - 1] == ' ' || line[ve - 1] == '\t')) --ve;
				if (std::string_view(line).substr(vs, ve - vs) == fromVal) {
					line.replace(vs, ve - vs, toVal);
					const ptrdiff_t delta = static_cast<ptrdiff_t>(toVal.size()) - static_cast<ptrdiff_t>(ve - vs);
					limit = static_cast<size_t>(static_cast<ptrdiff_t>(limit) + delta);
					pos = static_cast<size_t>(static_cast<ptrdiff_t>(rb) + delta) + 1;
					continue;
				}
			}
		}
		pos = rb + 1;
	}
}

void RewritePhiPredecessorLabel(std::string &line, std::string_view oldLabel, std::string_view newLabel)
{
	if (oldLabel == newLabel || oldLabel.empty())
		return;
	const std::string needle = "%" + std::string(oldLabel);
	const size_t semi = line.find(';');
	size_t limit = (semi == std::string::npos) ? line.size() : semi;
	size_t pos = 0;
	while (pos < limit && (pos = line.find(needle, pos)) != std::string::npos && pos < limit) {
		const size_t after = pos + needle.size();
		size_t p = pos;
		while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) --p;
		size_t q = after;
		while (q < limit && (line[q] == ' ' || line[q] == '\t')) ++q;
		const bool isPredSlot = (p > 0 && line[p - 1] == ',') && (q < limit && line[q] == ']');
		if (isPredSlot && (after >= limit || !IsIdentChar(line[after]))) {
			const std::string repl = "%" + std::string(newLabel);
			line.replace(pos, needle.size(), repl);
			const ptrdiff_t delta = static_cast<ptrdiff_t>(repl.size()) - static_cast<ptrdiff_t>(needle.size());
			limit = static_cast<size_t>(static_cast<ptrdiff_t>(limit) + delta);
			pos += repl.size();
		} else {
			pos = after;
		}
	}
}

// Replaces all %tok references (except label %tok and phi predecessor %tok) using tokenMap.
// Leaves numeric/literal tokens and comments untouched.
std::string RewriteHelperInstructionTokens(
	std::string_view instr,
	const std::unordered_map<std::string, std::string> &ssaMap,
	const std::unordered_map<std::string, std::string> &labelMap,
	bool isPhiInstr)
{
	std::string clean = StripInlineComment(instr);
	// Strip trailing inline metadata like ", !dbg !12" or ", !dx.controlflow.hints !74"
	{
		size_t search = 0;
		while (search < clean.size()) {
			const size_t comma = clean.find(',', search);
			if (comma == std::string::npos)
				break;
			std::string_view afterComma = Trim(std::string_view(clean).substr(comma + 1));
			if (afterComma.starts_with('!') && afterComma.size() > 1 &&
				std::isalpha(static_cast<unsigned char>(afterComma[1]))) {
				clean.resize(comma);
				clean = std::string(Trim(clean));
				break;
			}
			search = comma + 1;
		}
	}

	std::string out;
	out.reserve(clean.size() + 32);
	bool inQuotes = false;
	size_t i = 0;
	while (i < clean.size()) {
		const char c = clean[i];
		if (c == '"' && (i == 0 || clean[i - 1] != '\\')) {
			inQuotes = !inQuotes;
			out.push_back(c);
			++i;
			continue;
		}
		if (!inQuotes && c == '%') {
			size_t end = i + 1;
			while (end < clean.size() && IsIdentChar(clean[end]))
				++end;
			if (end > i + 1) {
				const std::string_view tok(clean.data() + i, end - i);
				const std::string_view bare = tok.substr(1);
				// Determine if this %tok is a basic-block label reference.
				bool isLabelRef = false;
				if (out.size() >= 6 && std::string_view(out).ends_with("label ")) {
					isLabelRef = true;
				} else if (isPhiInstr) {
					size_t p = out.size();
					while (p > 0 && (out[p - 1] == ' ' || out[p - 1] == '\t')) --p;
					size_t q = end;
					while (q < clean.size() && (clean[q] == ' ' || clean[q] == '\t')) ++q;
					if (p > 0 && out[p - 1] == ',' && q < clean.size() && clean[q] == ']')
						isLabelRef = true;
				}
				if (isLabelRef) {
					const auto lit = labelMap.find(std::string(bare));
					if (lit != labelMap.end()) {
						out.push_back('%');
						out.append(lit->second);
					} else {
						out.append(tok);
					}
				} else {
					const auto sit = ssaMap.find(std::string(tok));
					if (sit != ssaMap.end()) {
						out.append(sit->second);
					} else {
						out.append(tok);
					}
				}
				i = end;
				continue;
			}
		}
		out.push_back(c);
		++i;
	}
	return out;
}

// ============================================================================
// Parsed helper stage module
// ============================================================================

struct HelperAuxSrvRange {
	uint32_t lowerBound = 0;
	uint32_t rangeSize = 1;
};

struct HelperBlock {
	std::string origLabel;
	std::vector<std::string> lines;
};

struct HelperStageModule {
	ModuleMetadata md;
	std::vector<std::string> typeDecls;
	std::vector<std::string> funcDecls;
	std::vector<HelperBlock> blocks;
	std::unordered_map<uint32_t, HelperAuxSrvRange> srvRangeToAuxRange; // rangeId -> [lowerBound, lowerBound+rangeSize) in space120
	std::unordered_set<uint32_t> iniParamsCbvRanges;          // rangeId for b0, space120
	std::unordered_set<uint32_t> sampler0Ranges;              // rangeId for s0, space0
	std::unordered_map<uint32_t, uint32_t> inSigToTexcoordIdx;
	std::unordered_map<uint32_t, uint32_t> outSigToTargetIdx;
	bool usesIniParams = false;
	bool usesSampler0 = false;
	uint32_t maxAuxSlotUsedPlus1 = 0u;
};

struct HelperStoreSite {
	size_t blkIdx = 0;
	size_t lineIdx = 0;
	uint32_t targetIdx = 0;
	uint32_t col = 0;
	std::string valTok;
};

struct HostLoadInputInfo {
	size_t lineIdx = 0;
	size_t blockId = 0;
	uint32_t sigId = 0;
	uint32_t col = 0;
};

struct HostCbExtractInfo {
	std::string cbLoadSsa;
	std::string cbHandle;
	uint32_t cbRow = 0;
	uint32_t comp = 0;
	size_t cbHandleLineIdx = 0;
};

struct HostTexSampleInfo {
	bool found = false;
	size_t sampleLineIdx = 0;
	size_t sampleBlockId = 0;
	std::string sampleSsa;
	std::string srvHandle;
	std::array<std::string, 4> rgbaTokens{};
	std::array<size_t, 4> rgbaLineIdx{ SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX };
};

struct HostStoreInfo {
	size_t lineIdx = 0;
	size_t blockId = 0;
	uint32_t sigId = 0;
	uint32_t col = 0;
	std::string valueToken;
};

struct HostOutlineExitBlock {
	size_t blockId = 0;
	size_t firstStoreLineIdx = SIZE_MAX;
	std::array<const HostStoreInfo *, 3> t0Rgb{ nullptr, nullptr, nullptr };
	const HostStoreInfo *t1W = nullptr;
};

bool ParseHelperStageModule(std::span<const uint8_t> dxilBytes, HelperStageModule &out, std::string &diagnostics)
{
	out = {};
	const auto disasm = DX12DisassembleDxil(dxilBytes);
	if (!disasm || !disasm->GetStringLength()) {
		diagnostics = "failed to disassemble PB_DXIL_INLINE_V2 stage blob";
		return false;
	}
	const std::string_view listing(disasm->GetStringPointer(), disasm->GetStringLength());
	out.md = ParseModuleMetadata(listing);

	for (const auto &s : out.md.srvs) {
		if (s.space == kPbAuxSrvSpace) {
			const uint32_t sz = (s.rangeSize == 0u || s.rangeSize == UINT32_MAX) ? 1u : s.rangeSize;
			if (s.lowerBound >= kPbMaxAuxSrvCount || sz > kPbMaxAuxSrvCount - s.lowerBound) {
				diagnostics = "helper stage references aux SRV beyond kPbMaxAuxSrvCount";
				return false;
			}
			out.srvRangeToAuxRange[s.rangeId] = { s.lowerBound, sz };
			out.maxAuxSlotUsedPlus1 = (std::max)(out.maxAuxSlotUsedPlus1, s.lowerBound + sz);
		}
	}
	for (const auto &c : out.md.cbvs) {
		if (c.space == kPbIniParamsRootCbvSpace && c.lowerBound == kPbIniParamsRootCbvReg) {
			out.iniParamsCbvRanges.insert(c.rangeId);
			out.usesIniParams = true;
		}
	}
	for (const auto &sm : out.md.samplers) {
		if (sm.space == 0u && sm.lowerBound == 0u) {
			out.sampler0Ranges.insert(sm.rangeId);
			out.usesSampler0 = true;
		}
	}
	for (const auto &in : out.md.inputs) {
		if (EqualsIgnoreCase(in.semantic, "TEXCOORD"))
			out.inSigToTexcoordIdx[in.sigId] = in.semanticIndex;
	}
	for (const auto &o : out.md.outputs) {
		if (EqualsIgnoreCase(o.semantic, "SV_Target"))
			out.outSigToTargetIdx[o.sigId] = o.semanticIndex;
	}

	// Parse attributes map (#N -> "nounwind readnone")
	std::unordered_map<std::string, std::string> attrGroups;
	{
		size_t cur = 0;
		while (cur < listing.size()) {
			const size_t nl = listing.find('\n', cur);
			std::string_view line = Trim(listing.substr(cur, (nl == std::string_view::npos ? listing.size() : nl) - cur));
			cur = (nl == std::string_view::npos) ? listing.size() : nl + 1;
			if (!line.starts_with("attributes #"))
				continue;
			const size_t eq = line.find('=');
			const size_t lb = line.find('{', eq == std::string_view::npos ? 0 : eq);
			const size_t rb = line.find('}', lb == std::string_view::npos ? 0 : lb);
			if (eq != std::string_view::npos && lb != std::string_view::npos && rb != std::string_view::npos) {
				std::string key(Trim(line.substr(11, eq - 11)));
				std::string val(Trim(line.substr(lb + 1, rb - lb - 1)));
				attrGroups[std::move(key)] = std::move(val);
			}
		}
	}

	bool inFn = false;
	bool parsedFn = false;
	HelperBlock *curBlk = nullptr;
	size_t cur = 0;
	while (cur < listing.size()) {
		const size_t nl = listing.find('\n', cur);
		std::string_view rawLine = listing.substr(cur, (nl == std::string_view::npos ? listing.size() : nl) - cur);
		if (!rawLine.empty() && rawLine.back() == '\r')
			rawLine.remove_suffix(1);
		cur = (nl == std::string_view::npos) ? listing.size() : nl + 1;
		const std::string_view trimmed = Trim(rawLine);
		if (trimmed.empty())
			continue;

		if (!inFn) {
			if (!parsedFn && trimmed.starts_with("define ") && trimmed.find('{') != std::string_view::npos) {
				inFn = true;
				out.blocks.push_back(HelperBlock{ "0", {} });
				curBlk = &out.blocks.back();
			} else if (trimmed.starts_with("%dx.types.") && trimmed.find(" = type ") != std::string_view::npos) {
				out.typeDecls.emplace_back(trimmed);
			} else if (trimmed.starts_with("declare ") && trimmed.find("@dx.op.") != std::string_view::npos) {
				std::string decl(trimmed);
				// Replace trailing "#N" with resolved attribute text (strip dangling group ref).
				const size_t hash = decl.rfind(" #");
				if (hash != std::string::npos) {
					const std::string key(Trim(std::string_view(decl).substr(hash + 1)));
					const auto aIt = attrGroups.find(key);
					decl.resize(hash);
					if (aIt != attrGroups.end() && !aIt->second.empty()) {
						decl.push_back(' ');
						decl.append(aIt->second);
					}
				}
				out.funcDecls.push_back(std::move(decl));
			}
			continue;
		}

		if (trimmed == "}") {
			inFn = false;
			parsedFn = true;
			curBlk = nullptr;
			continue;
		}
		std::string lbl;
		if (TryParseBlockHeader(rawLine, lbl)) {
			if (out.blocks.size() == 1 && out.blocks[0].lines.empty()) {
				out.blocks[0].origLabel = std::move(lbl);
			} else {
				out.blocks.push_back(HelperBlock{ std::move(lbl), {} });
			}
			curBlk = &out.blocks.back();
			continue;
		}
		if (trimmed.front() == ';')
			continue;
		if (curBlk)
			curBlk->lines.emplace_back(trimmed);
	}

	if (!parsedFn || out.blocks.empty()) {
		diagnostics = "helper stage DXIL contains no entry function body";
		return false;
	}
	return true;
}

// ============================================================================
// Emitted SESE stage IR builder
// ============================================================================

struct StageInputBindings {
	std::array<std::string, 4> uv01{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	std::array<std::string, 4> norm{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	std::array<std::string, 4> view{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	std::array<std::string, 4> light{ "0.000000e+00", "5.000000e-01", "0x3FEBB67AE0000000", "0.000000e+00" };
	std::array<std::string, 4> val0{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	std::array<std::array<std::string, 4>, 3> carry{{
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
	}};
};

struct EmittedStageResult {
	std::string hoistedAllocas;
	std::string entryBranchAndBody; // ends with "\npb_inl<S>_cont:\n" (plus any output loads/prefix)
	std::string contLabel;
	std::array<std::string, 4> out0{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	std::array<bool, 4> out0Written{ false, false, false, false };
	std::array<std::array<std::string, 4>, 3> outCarry{{
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
	}};
	std::array<bool, 3> carryWritten{ false, false, false };
};

bool BuildEmittedStageIr(
	size_t stageIdx,
	const HelperStageModule &mod,
	const StageInputBindings &inputs,
	const std::string &entryIniHandle,
	const std::vector<std::string> &entryAuxHandles,
	const std::string &hostS0Handle,
	const std::string &indent,
	const std::string &prefixSetupCode,
	EmittedStageResult &out,
	std::string &diagnostics)
{
	out = {};
	const std::string sPfx = "pb_inl" + std::to_string(stageIdx) + "_";
	const std::string entryLabel = sPfx + "entry";
	const std::string contLabel = sPfx + "cont";
	out.contLabel = contLabel;

	std::unordered_map<std::string, std::string> labelMap;
	for (size_t b = 0; b < mod.blocks.size(); ++b) {
		if (b == 0)
			labelMap[mod.blocks[b].origLabel] = entryLabel;
		else
			labelMap[mod.blocks[b].origLabel] = sPfx + "b_" + SanitizeIdent(mod.blocks[b].origLabel);
	}

	// Pass 1: discover handle/input/alloca SSA definitions and ret/storeOutput structure.
	std::unordered_map<std::string, std::string> ssaMap;
	std::unordered_map<std::string, std::string> rawBindToTarget;
	std::vector<std::pair<size_t, size_t>> retSites; // (blockIdx, lineIdx)
	std::vector<HelperStoreSite> storeSites;
	std::array<std::array<uint32_t, 4>, 4> storeSiteCountByTargetCol{};

	for (size_t b = 0; b < mod.blocks.size(); ++b) {
		const auto &blk = mod.blocks[b];
		for (size_t l = 0; l < blk.lines.size(); ++l) {
			const std::string &line = blk.lines[l];
			if (Trim(line) == "ret void" || Trim(line).starts_with("ret ")) {
				retSites.emplace_back(b, l);
				continue;
			}
			ParsedStoreOutput st{};
			if (TryParseStoreOutputF32(line, st)) {
				const auto oIt = mod.outSigToTargetIdx.find(st.sigId);
				if (oIt != mod.outSigToTargetIdx.end() && oIt->second < 4u && st.col < 4u) {
					storeSites.push_back({ b, l, oIt->second, st.col, st.valueToken });
					++storeSiteCountByTargetCol[oIt->second][st.col];
				}
				continue;
			}
			std::string_view lhs, rhs;
			if (!TryParseSsaAssign(line, lhs, rhs))
				continue;
			const std::string lhsStr(lhs);

			// Handle mapping (SM 6.0..6.5)
			uint32_t resCls = 0, rangeId = 0, resIdx = 0, resSpace = 0, resLower = 0;
			if (TryParseCreateHandle(rhs, resCls, rangeId, resIdx)) {
				if (resCls == 0u) {
					const auto it = mod.srvRangeToAuxRange.find(rangeId);
					if (it == mod.srvRangeToAuxRange.end() ||
						resIdx < it->second.lowerBound ||
						(resIdx - it->second.lowerBound) >= it->second.rangeSize ||
						resIdx >= entryAuxHandles.size()) {
						diagnostics = "helper stage references unmapped aux SRV slot";
						return false;
					}
					ssaMap[lhsStr] = entryAuxHandles[resIdx];
					continue;
				}
				if (resCls == 2u && mod.iniParamsCbvRanges.contains(rangeId)) {
					ssaMap[lhsStr] = entryIniHandle;
					continue;
				}
				if (resCls == 3u && mod.sampler0Ranges.contains(rangeId)) {
					if (hostS0Handle.empty()) {
						diagnostics = "helper stage requires host s0 sampler handle";
						return false;
					}
					ssaMap[lhsStr] = hostS0Handle;
					continue;
				}
				diagnostics = "helper stage references unsupported SM6.0 resource handle";
				return false;
			}
			// Handle mapping (SM 6.6+)
			if (TryParseCreateHandleFromBinding(rhs, resCls, resSpace, resLower, resIdx)) {
				if (resCls == 0u && resSpace == kPbAuxSrvSpace) {
					if (resIdx < resLower || resIdx >= entryAuxHandles.size()) {
						diagnostics = "helper stage references unmapped SM6.6 aux SRV slot";
						return false;
					}
					rawBindToTarget[lhsStr] = entryAuxHandles[resIdx];
					continue;
				}
				if (resCls == 2u && resSpace == kPbIniParamsRootCbvSpace && resLower == kPbIniParamsRootCbvReg) {
					rawBindToTarget[lhsStr] = entryIniHandle;
					continue;
				}
				if (resCls == 3u && resSpace == 0u && resLower == 0u) {
					if (hostS0Handle.empty()) {
						diagnostics = "helper stage requires host s0 sampler handle";
						return false;
					}
					rawBindToTarget[lhsStr] = hostS0Handle;
					continue;
				}
				diagnostics = "helper stage references unsupported SM6.6 resource handle";
				return false;
			}
			std::string rawSrc;
			if (TryParseAnnotateHandle(rhs, rawSrc)) {
				const auto rbIt = rawBindToTarget.find(rawSrc);
				if (rbIt != rawBindToTarget.end()) {
					ssaMap[lhsStr] = rbIt->second;
					continue;
				}
				diagnostics = "helper stage references unmapped annotated handle";
				return false;
			}

			// Input mapping (TEXCOORD0..7)
			uint32_t inSig = 0, inRow = 0, inCol = 0;
			if (TryParseLoadInputF32(rhs, inSig, inRow, inCol)) {
				const auto it = mod.inSigToTexcoordIdx.find(inSig);
				std::string mapped = "0.000000e+00";
				if (it != mod.inSigToTexcoordIdx.end() && inCol < 4u) {
					switch (it->second) {
					case 0: mapped = inputs.uv01[inCol]; break;
					case 1: mapped = inputs.norm[inCol]; break;
					case 2: mapped = inputs.view[inCol]; break;
					case 3: mapped = inputs.light[inCol]; break;
					case 4: mapped = inputs.val0[inCol]; break;
					case 5: mapped = inputs.carry[0][inCol]; break;
					case 6: mapped = inputs.carry[1][inCol]; break;
					case 7: mapped = inputs.carry[2][inCol]; break;
					default: break;
					}
				}
				ssaMap[lhsStr] = std::move(mapped);
				continue;
			}

			// All other SSA defs get unique named SSA
			ssaMap[lhsStr] = "%" + sPfx + "v_" + SanitizeIdent(lhs.substr(1));
		}
	}

	if (retSites.empty()) {
		diagnostics = "helper stage has no return instruction";
		return false;
	}

	// Decide whether each (targetIdx, col) can be captured directly (single ret block & single store in it)
	// or needs a hoisted float alloca slot.
	const bool singleRetBlock = (retSites.size() == 1);
	const size_t singleRetBlkIdx = singleRetBlock ? retSites[0].first : SIZE_MAX;
	std::array<std::array<bool, 4>, 4> useAlloca{};
	std::array<std::array<std::string, 4>, 4> allocaVar{};
	std::array<std::array<bool, 4>, 4> hasAnyStore{};

	for (const auto &st : storeSites)
		hasAnyStore[st.targetIdx][st.col] = true;

	for (uint32_t t = 0; t < 4u; ++t) {
		for (uint32_t c = 0; c < 4u; ++c) {
			if (!hasAnyStore[t][c])
				continue;
			bool needsAlloca = !singleRetBlock || storeSiteCountByTargetCol[t][c] > 1u;
			if (!needsAlloca) {
				for (const auto &st : storeSites) {
					if (st.targetIdx == t && st.col == c && st.blkIdx != singleRetBlkIdx) {
						needsAlloca = true;
						break;
					}
				}
			}
			useAlloca[t][c] = needsAlloca;
			if (needsAlloca) {
				allocaVar[t][c] = "%" + sPfx + "retp_" + std::to_string(t) + "_" + std::to_string(c);
				out.hoistedAllocas.append("  ").append(allocaVar[t][c]).append(" = alloca float, align 4\n");
			}
		}
	}

	// Build entry branch + helper blocks + continuation block header.
	std::string ir;
	if (!prefixSetupCode.empty())
		ir.append(prefixSetupCode);
	ir.append(indent).append("br label %").append(entryLabel).push_back('\n');

	// Lookup storeOutput sites by (b, l)
	std::map<std::pair<size_t, size_t>, const HelperStoreSite *> storeByPos;
	for (const auto &st : storeSites)
		storeByPos[{ st.blkIdx, st.lineIdx }] = &st;

	for (size_t b = 0; b < mod.blocks.size(); ++b) {
		const auto &blk = mod.blocks[b];
		const std::string &newBlkLbl = labelMap[blk.origLabel];
		ir.append("\n").append(newBlkLbl).append(":\n");

		for (size_t l = 0; l < blk.lines.size(); ++l) {
			const std::string &line = blk.lines[l];
			const std::string_view tr = Trim(line);

			if (tr == "ret void" || tr.starts_with("ret ")) {
				ir.append(indent).append("br label %").append(contLabel).push_back('\n');
				continue;
			}

			if (const auto stIt = storeByPos.find({ b, l }); stIt != storeByPos.end()) {
				const HelperStoreSite &st = *stIt->second;
				std::string renamedVal = RewriteHelperInstructionTokens(st.valTok, ssaMap, labelMap, false);
				if (useAlloca[st.targetIdx][st.col]) {
					ir.append(indent).append("store float ").append(renamedVal)
						.append(", float* ").append(allocaVar[st.targetIdx][st.col]).append(", align 4\n");
				} else if (st.targetIdx == 0u) {
					out.out0[st.col] = std::move(renamedVal);
					out.out0Written[st.col] = true;
				} else if (st.targetIdx >= 1u && st.targetIdx <= 3u) {
					out.outCarry[st.targetIdx - 1u][st.col] = std::move(renamedVal);
					out.carryWritten[st.targetIdx - 1u] = true;
				}
				continue;
			}

			// Skip other storeOutput calls (e.g. unmapped semantics)
			if (tr.find("@dx.op.storeOutput.") != std::string_view::npos)
				continue;

			std::string_view lhs, rhs;
			if (TryParseSsaAssign(line, lhs, rhs)) {
				const std::string lhsStr(lhs);
				// Skip hoisted handle / input / annotateHandle lines
				uint32_t d0 = 0, d1 = 0, d2 = 0, d3 = 0;
				std::string ds;
				if (TryParseCreateHandle(rhs, d0, d1, d2) ||
					TryParseCreateHandleFromBinding(rhs, d0, d1, d2, d3) ||
					TryParseAnnotateHandle(rhs, ds) ||
					TryParseLoadInputF32(rhs, d0, d1, d2)) {
					continue;
				}
				// Hoist alloca instructions to host entry block
				if (rhs.starts_with("alloca ")) {
					const std::string newDef = ssaMap[lhsStr];
					out.hoistedAllocas.append("  ").append(newDef).append(" = ")
						.append(RewriteHelperInstructionTokens(rhs, ssaMap, labelMap, false)).push_back('\n');
					continue;
				}
				const bool isPhi = rhs.starts_with("phi ");
				const std::string newDef = ssaMap[lhsStr];
				ir.append(indent).append(newDef).append(" = ")
					.append(RewriteHelperInstructionTokens(rhs, ssaMap, labelMap, isPhi)).push_back('\n');
				continue;
			}

			// Non-assignment instructions (br, switch, store, call void, unreachable, etc.)
			ir.append(indent).append(RewriteHelperInstructionTokens(tr, ssaMap, labelMap, false)).push_back('\n');
		}
	}

	ir.append("\n").append(contLabel).append(":\n");

	// Emit continuation loads for any alloca-backed outputs
	for (uint32_t t = 0; t < 4u; ++t) {
		for (uint32_t c = 0; c < 4u; ++c) {
			if (!useAlloca[t][c])
				continue;
			const std::string loadName = "%" + sPfx + "out_" + std::to_string(t) + "_" + std::to_string(c);
			ir.append(indent).append(loadName).append(" = load float, float* ")
				.append(allocaVar[t][c]).append(", align 4\n");
			if (t == 0u) {
				out.out0[c] = loadName;
				out.out0Written[c] = true;
			} else if (t >= 1u && t <= 3u) {
				out.outCarry[t - 1u][c] = loadName;
				out.carryWritten[t - 1u] = true;
			}
		}
	}

	out.entryBranchAndBody = std::move(ir);
	return true;
}

std::string FormatLlvmFloat(float v)
{
	const double d = static_cast<double>(v);
	uint64_t bits = 0;
	std::memcpy(&bits, &d, sizeof(bits));
	char buf[32];
	std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
	return std::string(buf);
}

bool TryFindNormalizedVec3(const std::vector<FnLine> &fnLines, size_t startIdx, size_t endIdx,
	size_t reqBlockId, std::array<std::string, 3> &outVec, size_t &outReadyIdx,
	const std::string &excludeRsqrt = {})
{
	const size_t limit = (std::min)(endIdx, fnLines.size());
	for (size_t i = startIdx; i < limit; ++i) {
		if (reqBlockId != SIZE_MAX && fnLines[i].blockId != reqBlockId)
			continue;
		std::string_view lhs, rhs;
		if (!TryParseSsaAssign(fnLines[i].raw, lhs, rhs))
			continue;
		if (rhs.find("@dx.op.unary.f32(i32 25,") == std::string_view::npos)
			continue;
		const std::string rsqrtSsa(lhs);
		if (!excludeRsqrt.empty() && rsqrtSsa == excludeRsqrt)
			continue;
		std::array<std::string, 3> comps{};
		size_t found = 0;
		size_t lastIdx = i;
		for (size_t j = i + 1; j < (std::min)(i + 12, fnLines.size()) && found < 3; ++j) {
			if (fnLines[j].blockId != fnLines[i].blockId)
				break;
			std::string_view fl, fr;
			std::string a, b;
			if (TryParseSsaAssign(fnLines[j].raw, fl, fr) &&
				TryParseBinaryFloatOp(fr, "fmul", a, b) &&
				(a == rsqrtSsa || b == rsqrtSsa)) {
				comps[found++] = std::string(fl);
				lastIdx = j;
			}
		}
		if (found == 3) {
			outVec = comps;
			outReadyIdx = lastIdx;
			return true;
		}
	}
	return false;
}

bool MatchesTriplet(const std::array<std::string, 3> &a, const std::array<std::string, 3> &b) noexcept
{
	return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

struct PlannedSplice {
	size_t stageOrder = 0;
	DX12DxilInlineStageKind kind = DX12DxilInlineStageKind::ToonAlbedo;
	size_t anchorLineIdx = 0;
	size_t anchorBlockId = 0;
	bool insertBefore = false;
	const HelperStageModule *mod = nullptr;
	StageInputBindings inputs{};
	std::string prefixSetupCode;
	// Optional SSA rewrite rules (applied strictly after anchorLineIdx in dominated blocks)
	std::vector<std::pair<std::string, int>> out0Rewrites; // (hostSsa -> out0[col])
	// Optional direct storeOutput rewrites (lineIdx -> out0[col])
	std::vector<std::pair<size_t, int>> storeValRewrites;
	bool exportsCarry = false;
};

} // namespace

bool DX12ApplyDxilInlineV2ToListing(
	std::string &listing,
	int dxilMinor,
	const DX12ParsedPsEpilogue &epilogue,
	bool &outNeedsIniParams,
	uint32_t &outAuxSrvCount,
	std::vector<std::string> &outDecls,
	std::string &diagnostics)
{
	outNeedsIniParams = epilogue.usesIniParamsBuffer;
	outAuxSrvCount = epilogue.auxSrvCount;
	outDecls.clear();

	if (epilogue.inlineStages.empty()) {
		diagnostics = "PB_DXIL_INLINE_V2 has no inline stages";
		return false;
	}

	// 1. Parse host metadata (entry name, resources, input/output signatures)
	const ModuleMetadata hostMd = ParseModuleMetadata(listing);
	const bool isOutlineHostName = ContainsIgnoreCase(hostMd.entryFnName, "outline");

	// 2. Parse primary host function into line array + CFG
	size_t fnOpenLineEnd = SIZE_MAX;
	size_t fnCloseLineStart = SIZE_MAX;
	std::string fnEntryIndent = "  ";
	std::vector<FnLine> fnLines;
	std::vector<std::string> origBlockLabel;
	std::unordered_map<std::string, size_t> blockIdByLabel;
	std::vector<std::vector<std::string>> blockOutTargetLabels;

	{
		bool inFn = false;
		bool doneFn = false;
		size_t curBlk = 0;
		size_t cur = 0;
		while (cur < listing.size()) {
			const size_t nl = listing.find('\n', cur);
			const size_t lineEnd = (nl == std::string::npos) ? listing.size() : (nl + 1);
			std::string_view raw(listing.data() + cur, (nl == std::string::npos ? listing.size() : nl) - cur);
			if (!raw.empty() && raw.back() == '\r')
				raw.remove_suffix(1);
			const std::string_view tr = Trim(raw);

			if (!inFn) {
				if (!doneFn && tr.starts_with("define ") && tr.find('{') != std::string_view::npos) {
					inFn = true;
					fnOpenLineEnd = lineEnd;
					curBlk = 0;
					origBlockLabel.assign(1, "0");
					blockOutTargetLabels.assign(1, {});
					blockIdByLabel["0"] = 0;
					blockIdByLabel["entry"] = 0;
				}
			} else {
				std::string newLbl;
				const bool isLabel = TryParseBlockHeader(raw, newLbl);
				if (isLabel) {
					if (fnLines.empty() && origBlockLabel.size() == 1) {
						origBlockLabel[0] = newLbl;
						blockIdByLabel[newLbl] = 0;
					} else {
						curBlk = origBlockLabel.size();
						origBlockLabel.push_back(newLbl);
						blockOutTargetLabels.emplace_back();
						blockIdByLabel[newLbl] = curBlk;
					}
				}
				if (tr == "}") {
					fnCloseLineStart = cur;
					inFn = false;
					doneFn = true;
				} else {
					if (!isLabel && !tr.empty() && tr.front() != ';' && fnEntryIndent == "  ")
						fnEntryIndent = ExtractIndent(raw);
					std::string_view l, r;
					const bool isPhi = TryParseSsaAssign(raw, l, r) && r.starts_with("phi ");
					fnLines.push_back(FnLine{ curBlk, std::string(raw), ExtractIndent(raw), isPhi, isLabel });
					if (!isLabel)
						CollectBranchTargets(tr, blockOutTargetLabels[curBlk]);
				}
			}
			cur = lineEnd;
		}
	}

	if (fnOpenLineEnd == SIZE_MAX || fnCloseLineStart == SIZE_MAX || fnLines.empty()) {
		diagnostics = "PB_DXIL_INLINE_V2: host entry function body not found";
		return false;
	}

	std::vector<std::vector<size_t>> cfgSuccs(blockOutTargetLabels.size());
	for (size_t b = 0; b < blockOutTargetLabels.size(); ++b) {
		for (const std::string &lbl : blockOutTargetLabels[b]) {
			const auto it = blockIdByLabel.find(lbl);
			if (it != blockIdByLabel.end())
				cfgSuccs[b].push_back(it->second);
		}
	}

	// 3. Parse all helper stage DXIL modules and aggregate requirements
	std::vector<HelperStageModule> parsedStages(epilogue.inlineStages.size());
	bool anyUsesSampler0 = false;
	for (size_t i = 0; i < epilogue.inlineStages.size(); ++i) {
		const auto &st = epilogue.inlineStages[i];
		if (st.dxilBytes.empty()) {
			diagnostics = "PB_DXIL_INLINE_V2: stage DXIL bytes missing for " + st.blobRelPath;
			return false;
		}
		if (!ParseHelperStageModule(st.dxilBytes, parsedStages[i], diagnostics))
			return false;
		outNeedsIniParams = outNeedsIniParams || parsedStages[i].usesIniParams;
		outAuxSrvCount = (std::max)(outAuxSrvCount, parsedStages[i].maxAuxSlotUsedPlus1);
		anyUsesSampler0 = anyUsesSampler0 || parsedStages[i].usesSampler0;
	}
	if (outAuxSrvCount > kPbMaxAuxSrvCount) {
		diagnostics = "PB_DXIL_INLINE_V2: aux_srv_count exceeds kPbMaxAuxSrvCount";
		return false;
	}

	// 4. Collect host entry handles (SRV/CBV/Sampler), loadInput, cbufferLoadLegacy, and storeOutput groups
	std::unordered_map<std::string, size_t> ssaDefLine;
	std::unordered_map<std::string, HostLoadInputInfo> loadInputsBySsa;
	std::unordered_map<std::string, std::pair<std::string, uint32_t>> cbLoadBySsa;
	std::unordered_map<std::string, HostCbExtractInfo> cbExtractsBySsa;
	std::unordered_map<std::string, uint32_t> rawBindSrvSlot;
	std::unordered_map<uint32_t, std::string> srvHandleBySlot;
	std::unordered_map<std::string, std::string> rawBindSampler;
	std::string hostS0Handle;
	std::vector<HostStoreInfo> allStores;
	std::map<size_t, std::vector<HostStoreInfo>> storesByBlock;

	const auto hostS0RangeId = FindSamplerRangeId(hostMd, 0u, 0u);
	std::unordered_set<uint32_t> hostSrvSlotsPresent;
	std::unordered_set<uint32_t> hostSpace0SrvRangeIds;
	for (const auto &s : hostMd.srvs) {
		if (s.space == 0u) {
			hostSpace0SrvRangeIds.insert(s.rangeId);
			for (uint32_t k = 0; k < (std::min)(s.rangeSize, 32u); ++k)
				hostSrvSlotsPresent.insert(s.lowerBound + k);
		}
	}

	for (size_t i = 0; i < fnLines.size(); ++i) {
		const auto &fl = fnLines[i];
		ParsedStoreOutput st{};
		if (TryParseStoreOutputF32(fl.raw, st) && st.row == 0u) {
			HostStoreInfo si{ i, fl.blockId, st.sigId, st.col, st.valueToken };
			allStores.push_back(si);
			storesByBlock[fl.blockId].push_back(si);
			continue;
		}
		std::string_view lhs, rhs;
		if (!TryParseSsaAssign(fl.raw, lhs, rhs))
			continue;
		const std::string lhsStr(lhs);
		ssaDefLine[lhsStr] = i;

		uint32_t rCls = 0, rId = 0, rIdx = 0, rSpc = 0, rLow = 0;
		if (TryParseCreateHandle(rhs, rCls, rId, rIdx)) {
			if (rCls == 0u && hostSpace0SrvRangeIds.contains(rId) && !srvHandleBySlot.contains(rIdx)) {
				srvHandleBySlot[rIdx] = lhsStr;
			} else if (rCls == 3u && fl.blockId == 0 && hostS0RangeId.has_value() &&
				rId == *hostS0RangeId && rIdx == 0u && hostS0Handle.empty()) {
				hostS0Handle = lhsStr;
			}
			continue;
		}
		if (TryParseCreateHandleFromBinding(rhs, rCls, rSpc, rLow, rIdx)) {
			if (rCls == 0u && rSpc == 0u) {
				rawBindSrvSlot[lhsStr] = rIdx;
			} else if (rCls == 3u && rSpc == 0u && rLow == 0u && rIdx == 0u && fl.blockId == 0) {
				rawBindSampler[lhsStr] = lhsStr;
			}
			continue;
		}
		std::string rawSrc;
		if (TryParseAnnotateHandle(rhs, rawSrc)) {
			if (const auto sIt = rawBindSrvSlot.find(rawSrc); sIt != rawBindSrvSlot.end() && !srvHandleBySlot.contains(sIt->second))
				srvHandleBySlot[sIt->second] = lhsStr;
			else if (rawBindSampler.contains(rawSrc) && fl.blockId == 0 && hostS0Handle.empty())
				hostS0Handle = lhsStr;
			continue;
		}

		uint32_t inSig = 0, inRow = 0, inCol = 0;
		if (TryParseLoadInputF32(rhs, inSig, inRow, inCol) && inRow == 0u) {
			loadInputsBySsa[lhsStr] = { i, fl.blockId, inSig, inCol };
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
					std::string_view hp = Trim(args.substr(c0 + 1, c1 - c0 - 1));
					std::string_view rpPart = Trim(args.substr(c1 + 1));
					uint32_t row = 0;
					if (hp.starts_with("%dx.types.Handle ") && rpPart.starts_with("i32 ") &&
						ParseUint32(rpPart.substr(4), row)) {
						cbLoadBySsa[lhsStr] = { std::string(Trim(hp.substr(17))), row };
					}
				}
			}
			continue;
		}
		std::string cbSrc;
		uint32_t cbComp = 0;
		if (TryParseExtractValue(rhs, "extractvalue %dx.types.CBufRet.f32 ", cbSrc, cbComp) && cbComp < 4u) {
			if (const auto cbIt = cbLoadBySsa.find(cbSrc); cbIt != cbLoadBySsa.end()) {
				const auto hDef = ssaDefLine.find(cbIt->second.first);
				cbExtractsBySsa[lhsStr] = {
					cbSrc, cbIt->second.first, cbIt->second.second, cbComp,
					hDef != ssaDefLine.end() ? hDef->second : SIZE_MAX
				};
			}
		}
	}

	// Resolve primary sample call for a given slot
	const auto findTexSample = [&](uint32_t slot) -> HostTexSampleInfo {
		HostTexSampleInfo info{};
		const auto hIt = srvHandleBySlot.find(slot);
		if (hIt == srvHandleBySlot.end())
			return info;
		for (size_t i = 0; i < fnLines.size(); ++i) {
			std::string_view lhs, rhs;
			if (!TryParseSsaAssign(fnLines[i].raw, lhs, rhs))
				continue;
			if (!IsSampleCallOnHandle(rhs, hIt->second))
				continue;
			info.found = true;
			info.sampleLineIdx = i;
			info.sampleBlockId = fnLines[i].blockId;
			info.sampleSsa.assign(lhs);
			info.srvHandle = hIt->second;
			for (size_t j = i + 1; j < fnLines.size() && fnLines[j].blockId == info.sampleBlockId; ++j) {
				std::string_view el, er;
				if (!TryParseSsaAssign(fnLines[j].raw, el, er))
					continue;
				std::string src;
				uint32_t comp = 0;
				if (TryParseExtractValue(er, "extractvalue %dx.types.ResRet.f32 ", src, comp) &&
					src == info.sampleSsa && comp < 4u && info.rgbaLineIdx[comp] == SIZE_MAX) {
					info.rgbaTokens[comp].assign(el);
					info.rgbaLineIdx[comp] = j;
				}
			}
			break;
		}
		return info;
	};

	const HostTexSampleInfo t3Sample = findTexSample(3u);
	const HostTexSampleInfo t4Sample = findTexSample(4u);
	const bool hasMainToonTbnChain =
		hostSrvSlotsPresent.contains(3u) && hostSrvSlotsPresent.contains(4u) &&
		hostSrvSlotsPresent.contains(5u) && hostSrvSlotsPresent.contains(6u);

	// Helper: locate entry-block loadInput for TEXCOORD<idx>.xy or synthesize it.
	std::string entryExtraLoadsAndHandles;
	const auto tex0Sig = FindSigId(hostMd.inputs, "TEXCOORD", 0u);
	uint32_t tex1Cols = 0;
	const auto tex1Sig = FindSigId(hostMd.inputs, "TEXCOORD", 1u, &tex1Cols);
	const auto target0Sig = FindSigId(hostMd.outputs, "SV_Target", 0u);
	const auto target1Sig = FindSigId(hostMd.outputs, "SV_Target", 1u);
	const auto target2Sig = FindSigId(hostMd.outputs, "SV_Target", 2u);

	auto findEntryLoadInput = [&](uint32_t sigId, uint32_t col) -> std::string {
		for (const auto &[ssa, meta] : loadInputsBySsa) {
			if (meta.blockId == 0 && meta.sigId == sigId && meta.col == col)
				return ssa;
		}
		return {};
	};

	std::array<std::string, 4> uv01{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" };
	bool needLoadInputDecl = false;
	if (tex0Sig.has_value()) {
		for (uint32_t c = 0; c < 2u; ++c) {
			std::string ssa = findEntryLoadInput(*tex0Sig, c);
			if (ssa.empty()) {
				ssa = "%pb_inl_uv0_" + std::to_string(c);
				entryExtraLoadsAndHandles.append(fnEntryIndent).append(ssa)
					.append(" = call float @dx.op.loadInput.f32(i32 4, i32 ")
					.append(std::to_string(*tex0Sig)).append(", i32 0, i8 ")
					.append(std::to_string(c)).append(", i32 undef)\n");
				needLoadInputDecl = true;
			}
			uv01[c] = std::move(ssa);
		}
	}
	if (tex1Sig.has_value() && tex1Cols >= 2u) {
		for (uint32_t c = 0; c < 2u; ++c) {
			std::string ssa = findEntryLoadInput(*tex1Sig, c);
			if (ssa.empty()) {
				ssa = "%pb_inl_uv1_" + std::to_string(c);
				entryExtraLoadsAndHandles.append(fnEntryIndent).append(ssa)
					.append(" = call float @dx.op.loadInput.f32(i32 4, i32 ")
					.append(std::to_string(*tex1Sig)).append(", i32 0, i8 ")
					.append(std::to_string(c)).append(", i32 undef)\n");
				needLoadInputDecl = true;
			}
			uv01[2u + c] = std::move(ssa);
		}
	}

	bool needCreateHandleDecl = false;
	bool needCreateHandleFromBindDecl = false;
	if (anyUsesSampler0 && hostS0Handle.empty()) {
		if (!hostS0RangeId.has_value()) {
			diagnostics = "PB_DXIL_INLINE_V2: helper requires s0 sampler but host has no s0,space0";
			return false;
		}
		hostS0Handle = "%pb_inl_s0h";
		if (dxilMinor >= 6) {
			entryExtraLoadsAndHandles.append(fnEntryIndent)
				.append("%pb_inl_s0h_raw = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 0, i8 3 }, i32 0, i1 false)\n");
			entryExtraLoadsAndHandles.append(fnEntryIndent)
				.append("%pb_inl_s0h = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %pb_inl_s0h_raw, %dx.types.ResourceProperties { i32 14, i32 0 })\n");
			needCreateHandleFromBindDecl = true;
		} else {
			entryExtraLoadsAndHandles.append(fnEntryIndent)
				.append("%pb_inl_s0h = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 ")
				.append(std::to_string(*hostS0RangeId)).append(", i32 0, i1 false)\n");
			needCreateHandleDecl = true;
		}
	}

	// 5. Discover the 6 semantic anchors in host PS
	// Anchor A: ToonCelShade (%shade feeding fadd +/-1/3) + dot3(N, L)
	bool hasCelShade = false;
	std::string shadeSsa;
	size_t shadeDefLine = SIZE_MAX;
	size_t shadeBlockId = 0;
	for (size_t i = 0; i + 1 < fnLines.size(); ++i) {
		std::string_view lA, rA, lB, rB;
		std::string a1, a2, b1, b2;
		if (!TryParseSsaAssign(fnLines[i].raw, lA, rA) || !TryParseBinaryFloatOp(rA, "fadd", a1, a2))
			continue;
		if (a1 != "0x3FD554C980000000" && a2 != "0x3FD554C980000000")
			continue;
		const std::string cand = (a2 == "0x3FD554C980000000") ? a1 : a2;
		if (cand.empty() || cand[0] != '%')
			continue;
		const size_t lookEnd = (std::min)(fnLines.size(), i + 4);
		bool foundNeg = false;
		for (size_t j = i + 1; j < lookEnd && fnLines[j].blockId == fnLines[i].blockId; ++j) {
			if (TryParseSsaAssign(fnLines[j].raw, lB, rB) && TryParseBinaryFloatOp(rB, "fadd", b1, b2) &&
				((b1 == cand && b2 == "0xBFD554C980000000") || (b2 == cand && b1 == "0xBFD554C980000000"))) {
				foundNeg = true;
				break;
			}
		}
		if (foundNeg) {
			if (const auto dIt = ssaDefLine.find(cand); dIt != ssaDefLine.end()) {
				hasCelShade = true;
				shadeSsa = cand;
				shadeDefLine = dIt->second;
				shadeBlockId = fnLines[shadeDefLine].blockId;
				break;
			}
		}
	}

	// Anchor B: ToonAlbedo (t3 RGB -> optional tint fmul -> optional decal select) + N + V + L
	bool hasToonAlbedo = false;
	std::array<std::string, 3> dregRgb{};
	std::array<size_t, 3> dregDefLine{ SIZE_MAX, SIZE_MAX, SIZE_MAX };
	size_t dregBlockId = 0;
	std::array<std::string, 3> hostN{};
	bool hasN = false;
	size_t nReadyLineIdx = SIZE_MAX;
	size_t nBlockId = 0;
	bool synthesizeNFromGeom = false;
	std::array<std::string, 3> geomNSrc{};

	std::array<std::string, 3> hostV{};
	bool hasV = false;
	bool useExistingV = false;
	size_t vReadyLineIdx = SIZE_MAX;
	size_t vBlockId = 0;
	std::string camCbHandle;
	uint32_t camCbRow = 0;
	size_t camCbHandleLineIdx = SIZE_MAX;
	std::array<std::string, 3> worldPosSsa{};
	size_t worldPosMaxLineIdx = 0;

	std::array<std::string, 3> hostL{ "0.000000e+00", "5.000000e-01", "0x3FEBB67AE0000000" };
	bool hasRealL = false;
	size_t dotLightLineIdx = SIZE_MAX;
	size_t albedoSpliceLineIdx = SIZE_MAX;
	size_t albedoSpliceBlockId = 0;
	std::vector<size_t> dregAllUses;

	const auto collectUsesAfter = [&](const std::string &tok, size_t defLine) -> std::vector<size_t> {
		std::vector<size_t> u;
		const size_t defBlk = fnLines[defLine].blockId;
		for (size_t k = 0; k < fnLines.size(); ++k) {
			if (fnLines[k].blockId == defBlk && k <= defLine)
				continue;
			if (LineUsesSsaToken(fnLines[k].raw, tok))
				u.push_back(k);
		}
		return u;
	};

	const auto ssaDominatesPoint = [&](const std::string &tok, size_t targetBlk, size_t targetLine, bool beforeTarget) -> bool {
		if (tok.empty() || tok[0] != '%')
			return true;
		const auto it = ssaDefLine.find(tok);
		if (it == ssaDefLine.end())
			return false;
		const size_t defLine = it->second;
		const size_t defBlk = fnLines[defLine].blockId;
		if (defBlk == targetBlk)
			return beforeTarget ? (defLine < targetLine) : (defLine <= targetLine);
		return BlockDominates(cfgSuccs, defBlk, targetBlk);
	};

	if (!isOutlineHostName && t3Sample.found &&
		t3Sample.rgbaLineIdx[0] != SIZE_MAX && t3Sample.rgbaLineIdx[1] != SIZE_MAX && t3Sample.rgbaLineIdx[2] != SIZE_MAX) {
		dregRgb = { t3Sample.rgbaTokens[0], t3Sample.rgbaTokens[1], t3Sample.rgbaTokens[2] };
		dregDefLine = { t3Sample.rgbaLineIdx[0], t3Sample.rgbaLineIdx[1], t3Sample.rgbaLineIdx[2] };
		dregBlockId = t3Sample.sampleBlockId;

		// Optional 1-use material tint fmul hop
		std::array<std::vector<size_t>, 3> uses;
		for (int c = 0; c < 3; ++c)
			uses[c] = collectUsesAfter(dregRgb[c], dregDefLine[c]);
		if (uses[0].size() == 1 && uses[1].size() == 1 && uses[2].size() == 1) {
			std::array<std::string, 3> tintLhs{};
			std::array<size_t, 3> tintLine{};
			bool allFmul = true;
			for (int c = 0; c < 3; ++c) {
				const size_t u = uses[c][0];
				std::string_view fl, fr;
				std::string a, b;
				if (fnLines[u].blockId != dregBlockId || !TryParseSsaAssign(fnLines[u].raw, fl, fr) ||
					!TryParseBinaryFloatOp(fr, "fmul", a, b)) {
					allFmul = false;
					break;
				}
				tintLhs[c].assign(fl);
				tintLine[c] = u;
			}
			if (allFmul) {
				dregRgb = tintLhs;
				dregDefLine = tintLine;
				for (int c = 0; c < 3; ++c)
					uses[c] = collectUsesAfter(dregRgb[c], dregDefLine[c]);
			}
		}

		// Optional secondary decal blend ending in 3-channel same-cond select in dregBlockId
		{
			std::array<size_t, 3> selLine{ SIZE_MAX, SIZE_MAX, SIZE_MAX };
			std::array<std::string, 3> selLhs{};
			std::string sharedCond;
			bool okDecal = true;
			for (int c = 0; c < 3; ++c) {
				if (uses[c].empty()) { okDecal = false; break; }
				const size_t lastUse = uses[c].back();
				if (fnLines[lastUse].blockId != dregBlockId) { okDecal = false; break; }
				std::string_view sl, sr;
				std::string cond, tVal, fVal;
				if (!TryParseSsaAssign(fnLines[lastUse].raw, sl, sr) ||
					!TryParseSelectFloat(sr, cond, tVal, fVal) ||
					(tVal != dregRgb[c] && fVal != dregRgb[c])) {
					okDecal = false;
					break;
				}
				if (c == 0) sharedCond = cond;
				else if (cond != sharedCond) { okDecal = false; break; }
				// Ensure all earlier uses of dregRgb[c] are inside dregBlockId & within small decal window
				for (size_t u : uses[c]) {
					if (fnLines[u].blockId != dregBlockId || u > lastUse || (lastUse - u) > 20) {
						okDecal = false;
						break;
					}
				}
				if (!okDecal) break;
				selLine[c] = lastUse;
				selLhs[c].assign(sl);
			}
			if (okDecal) {
				dregRgb = selLhs;
				dregDefLine = selLine;
				for (int c = 0; c < 3; ++c)
					uses[c] = collectUsesAfter(dregRgb[c], dregDefLine[c]);
			}
		}

		size_t firstDregUse = SIZE_MAX;
		for (int c = 0; c < 3; ++c) {
			for (size_t u : uses[c]) {
				firstDregUse = (std::min)(firstDregUse, u);
				dregAllUses.push_back(u);
			}
		}
		const size_t maxDregDef = (std::max)({ dregDefLine[0], dregDefLine[1], dregDefLine[2] });

		if (firstDregUse != SIZE_MAX) {
			// Discover World Normal N
			if (t4Sample.found && BlockDominates(cfgSuccs, t4Sample.sampleBlockId, dregBlockId)) {
				std::array<std::string, 3> candN{};
				size_t candReady = SIZE_MAX;
				if (TryFindNormalizedVec3(fnLines, t4Sample.sampleLineIdx + 1, t4Sample.sampleLineIdx + 120,
					t4Sample.sampleBlockId, candN, candReady) &&
					(t4Sample.sampleBlockId != dregBlockId || candReady < firstDregUse)) {
					hostN = candN;
					nReadyLineIdx = candReady;
					nBlockId = fnLines[candReady].blockId;
					hasN = true;
				}
			}
			if (!hasN) {
				std::array<std::string, 3> col2BySig{};
				size_t maxDef = 0;
				for (const auto &[ssa, meta] : loadInputsBySsa) {
					if (BlockDominates(cfgSuccs, meta.blockId, dregBlockId) &&
						meta.col == 2u && meta.sigId >= 2u && meta.sigId <= 4u &&
						(meta.blockId != dregBlockId || meta.lineIdx < firstDregUse)) {
						col2BySig[meta.sigId - 2u] = ssa;
						maxDef = (std::max)(maxDef, meta.lineIdx);
					}
				}
				if (!col2BySig[0].empty() && !col2BySig[1].empty() && !col2BySig[2].empty()) {
					geomNSrc = col2BySig;
					nReadyLineIdx = maxDef;
					nBlockId = fnLines[maxDef].blockId;
					synthesizeNFromGeom = true;
					hasN = true;
				}
			}
			if (!hasN) {
				std::array<std::string, 3> candN{};
				size_t candReady = SIZE_MAX;
				if (TryFindNormalizedVec3(fnLines, 0, firstDregUse, dregBlockId, candN, candReady)) {
					hostN = candN;
					nReadyLineIdx = candReady;
					nBlockId = fnLines[candReady].blockId;
					hasN = true;
				}
			}

			// Discover World View V (camPos cbuffer - worldPos loadInput)
			for (size_t i = 0; i + 2 < fnLines.size(); ++i) {
				std::string_view l0, r0, l1, r1, l2, r2;
				if (!TryParseSsaAssign(fnLines[i].raw, l0, r0) ||
					!TryParseSsaAssign(fnLines[i + 1].raw, l1, r1) ||
					!TryParseSsaAssign(fnLines[i + 2].raw, l2, r2))
					continue;
				std::string a0, b0, a1, b1, a2, b2;
				if (!TryParseBinaryFloatOp(r0, "fsub", a0, b0) ||
					!TryParseBinaryFloatOp(r1, "fsub", a1, b1) ||
					!TryParseBinaryFloatOp(r2, "fsub", a2, b2))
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
				if (!BlockDominates(cfgSuccs, w0->second.blockId, dregBlockId) ||
					!BlockDominates(cfgSuccs, w1->second.blockId, dregBlockId) ||
					!BlockDominates(cfgSuccs, w2->second.blockId, dregBlockId))
					continue;
				if (c0->second.cbHandleLineIdx != SIZE_MAX &&
					!BlockDominates(cfgSuccs, fnLines[c0->second.cbHandleLineIdx].blockId, dregBlockId))
					continue;
				camCbHandle = c0->second.cbHandle;
				camCbRow = c0->second.cbRow;
				camCbHandleLineIdx = c0->second.cbHandleLineIdx;
				worldPosSsa = { b0, b1, b2 };
				worldPosMaxLineIdx = (std::max)({ w0->second.lineIdx, w1->second.lineIdx, w2->second.lineIdx });
				hasV = true;
				std::array<std::string, 3> exV{};
				size_t exVIdx = SIZE_MAX;
				if (TryFindNormalizedVec3(fnLines, i + 3, i + 20, fnLines[i].blockId, exV, exVIdx)) {
					hostV = exV;
					vReadyLineIdx = exVIdx;
					vBlockId = fnLines[exVIdx].blockId;
					useExistingV = true;
				}
				break;
			}

			// Discover real 3D light vector L from dot3(N, L) preceding %shade
			if (hasCelShade && hasN) {
				const size_t scanStart = (shadeDefLine > 24) ? (shadeDefLine - 24) : 0;
				for (size_t k = shadeDefLine; k > scanStart; --k) {
					const size_t j = k - 1;
					if (fnLines[j].blockId != shadeBlockId)
						break;
					std::string_view dl, dr;
					std::array<std::string, 3> da{}, db{};
					if (TryParseSsaAssign(fnLines[j].raw, dl, dr) && TryParseDot3Call(dr, da, db)) {
						if (MatchesTriplet(da, hostN)) {
							hostL = db;
							hasRealL = true;
							dotLightLineIdx = j;
							break;
						}
						if (MatchesTriplet(db, hostN)) {
							hostL = da;
							hasRealL = true;
							dotLightLineIdx = j;
							break;
						}
					}
				}
			}

			// Choose optimal ToonAlbedo splice point
			bool preferDotLight = false;
			if (hasCelShade && hasRealL && hasN && hasV && dotLightLineIdx != SIZE_MAX) {
				const bool dregDom = BlockDominates(cfgSuccs, dregBlockId, shadeBlockId) &&
					(dregBlockId != shadeBlockId || maxDregDef < dotLightLineIdx);
				const bool nDom = BlockDominates(cfgSuccs, nBlockId, shadeBlockId) &&
					(nBlockId != shadeBlockId || nReadyLineIdx <= dotLightLineIdx);
				const bool vDom = useExistingV ?
					(BlockDominates(cfgSuccs, vBlockId, shadeBlockId) && (vBlockId != shadeBlockId || vReadyLineIdx <= dotLightLineIdx)) :
					(BlockDominates(cfgSuccs, fnLines[worldPosMaxLineIdx].blockId, shadeBlockId) &&
					 (camCbHandleLineIdx == SIZE_MAX || BlockDominates(cfgSuccs, fnLines[camCbHandleLineIdx].blockId, shadeBlockId)));
				bool allUsersAfter = true;
				for (size_t u : dregAllUses) {
					if (!BlockDominates(cfgSuccs, shadeBlockId, fnLines[u].blockId) ||
						(fnLines[u].blockId == shadeBlockId && u <= dotLightLineIdx)) {
						allUsersAfter = false;
						break;
					}
				}
				if (dregDom && nDom && vDom && allUsersAfter) {
					preferDotLight = true;
					albedoSpliceLineIdx = dotLightLineIdx;
					albedoSpliceBlockId = shadeBlockId;
				}
			}

			if (preferDotLight) {
				hasToonAlbedo = true;
			} else if (hasN && hasV) {
				size_t afterIdx = maxDregDef;
				if (nBlockId == dregBlockId)
					afterIdx = (std::max)(afterIdx, nReadyLineIdx);
				if (useExistingV && vBlockId == dregBlockId && vReadyLineIdx < firstDregUse)
					afterIdx = (std::max)(afterIdx, vReadyLineIdx);
				else if (!useExistingV && fnLines[worldPosMaxLineIdx].blockId == dregBlockId)
					afterIdx = (std::max)(afterIdx, worldPosMaxLineIdx);
				if (camCbHandleLineIdx != SIZE_MAX && fnLines[camCbHandleLineIdx].blockId == dregBlockId)
					afterIdx = (std::max)(afterIdx, camCbHandleLineIdx);
				if (fnLines[afterIdx].blockId == dregBlockId && afterIdx < firstDregUse) {
					bool allDom = true;
					for (size_t u : dregAllUses) {
						if (!BlockDominates(cfgSuccs, dregBlockId, fnLines[u].blockId)) {
							allDom = false;
							break;
						}
					}
					if (allDom) {
						albedoSpliceLineIdx = afterIdx;
						albedoSpliceBlockId = dregBlockId;
						hasToonAlbedo = true;
						// Fallback scan for any dot3(N, ...) before afterIdx
						if (!hasRealL) {
							for (size_t j = afterIdx; j > 0; --j) {
								if (fnLines[j - 1].blockId != dregBlockId)
									break;
								std::string_view dl, dr;
								std::array<std::string, 3> da{}, db{};
								if (TryParseSsaAssign(fnLines[j - 1].raw, dl, dr) && TryParseDot3Call(dr, da, db)) {
									if (MatchesTriplet(da, hostN)) { hostL = db; hasRealL = true; break; }
									if (MatchesTriplet(db, hostN)) { hostL = da; hasRealL = true; break; }
								}
							}
						}
					}
				}
			}
		}
	}

	// Build inline N/V synthesis snippet only if ToonAlbedo is actually requested & matched.
	const bool willEmitAlbedoStage = hasToonAlbedo && std::any_of(
		epilogue.inlineStages.begin(), epilogue.inlineStages.end(),
		[](const DX12DxilInlineStageSpec &s) { return s.kind == DX12DxilInlineStageKind::ToonAlbedo; });
	std::string albedoNvSetup;
	if (willEmitAlbedoStage) {
		const std::string &ind = fnLines[albedoSpliceLineIdx].indent;
		if (synthesizeNFromGeom) {
			albedoNvSetup.append(ind).append("%pb_inl_nd2 = call float @dx.op.dot3.f32(i32 55, float ")
				.append(geomNSrc[0]).append(", float ").append(geomNSrc[1]).append(", float ").append(geomNSrc[2])
				.append(", float ").append(geomNSrc[0]).append(", float ").append(geomNSrc[1]).append(", float ").append(geomNSrc[2]).append(")\n");
			albedoNvSetup.append(ind).append("%pb_inl_ndm = call float @dx.op.binary.f32(i32 35, float 0x3810000000000000, float %pb_inl_nd2)\n");
			albedoNvSetup.append(ind).append("%pb_inl_nrs = call float @dx.op.unary.f32(i32 25, float %pb_inl_ndm)\n");
			albedoNvSetup.append(ind).append("%pb_inl_nx = fmul fast float %pb_inl_nrs, ").append(geomNSrc[0]).push_back('\n');
			albedoNvSetup.append(ind).append("%pb_inl_ny = fmul fast float %pb_inl_nrs, ").append(geomNSrc[1]).push_back('\n');
			albedoNvSetup.append(ind).append("%pb_inl_nz = fmul fast float %pb_inl_nrs, ").append(geomNSrc[2]).push_back('\n');
			hostN = { "%pb_inl_nx", "%pb_inl_ny", "%pb_inl_nz" };
		}
		if (!useExistingV) {
			albedoNvSetup.append(ind).append("%pb_inl_cam = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ")
				.append(camCbHandle).append(", i32 ").append(std::to_string(camCbRow)).append(")\n");
			albedoNvSetup.append(ind).append("%pb_inl_cx = extractvalue %dx.types.CBufRet.f32 %pb_inl_cam, 0\n");
			albedoNvSetup.append(ind).append("%pb_inl_cy = extractvalue %dx.types.CBufRet.f32 %pb_inl_cam, 1\n");
			albedoNvSetup.append(ind).append("%pb_inl_cz = extractvalue %dx.types.CBufRet.f32 %pb_inl_cam, 2\n");
			albedoNvSetup.append(ind).append("%pb_inl_dx = fsub fast float %pb_inl_cx, ").append(worldPosSsa[0]).push_back('\n');
			albedoNvSetup.append(ind).append("%pb_inl_dy = fsub fast float %pb_inl_cy, ").append(worldPosSsa[1]).push_back('\n');
			albedoNvSetup.append(ind).append("%pb_inl_dz = fsub fast float %pb_inl_cz, ").append(worldPosSsa[2]).push_back('\n');
			albedoNvSetup.append(ind).append("%pb_inl_vd2 = call float @dx.op.dot3.f32(i32 55, float %pb_inl_dx, float %pb_inl_dy, float %pb_inl_dz, float %pb_inl_dx, float %pb_inl_dy, float %pb_inl_dz)\n");
			albedoNvSetup.append(ind).append("%pb_inl_vdm = call float @dx.op.binary.f32(i32 35, float 0x3810000000000000, float %pb_inl_vd2)\n");
			albedoNvSetup.append(ind).append("%pb_inl_vrs = call float @dx.op.unary.f32(i32 25, float %pb_inl_vdm)\n");
			albedoNvSetup.append(ind).append("%pb_inl_vx = fmul fast float %pb_inl_vrs, %pb_inl_dx\n");
			albedoNvSetup.append(ind).append("%pb_inl_vy = fmul fast float %pb_inl_vrs, %pb_inl_dy\n");
			albedoNvSetup.append(ind).append("%pb_inl_vz = fmul fast float %pb_inl_vrs, %pb_inl_dz\n");
			hostV = { "%pb_inl_vx", "%pb_inl_vy", "%pb_inl_vz" };
		}
	}

	// Anchor C: ToonPaint (before %m96 = %metal * 0.96; %invM = 0.96 - %m96; %d0..2 = %paint0..2 * %invM)
	bool hasToonPaint = false;
	size_t paintLineIdx = SIZE_MAX;
	size_t paintBlockId = 0;
	std::array<std::string, 3> paintRgb{};
	for (size_t i = 0; i + 4 < fnLines.size(); ++i) {
		std::string_view mL, mR, invL, invR;
		std::string mA, mB, invA, invB;
		if (!TryParseSsaAssign(fnLines[i].raw, mL, mR) || !TryParseBinaryFloatOp(mR, "fmul", mA, mB))
			continue;
		if (mA != "0x3FEEB851E0000000" && mB != "0x3FEEB851E0000000")
			continue;
		if (!TryParseSsaAssign(fnLines[i + 1].raw, invL, invR) || !TryParseBinaryFloatOp(invR, "fsub", invA, invB))
			continue;
		if (invA != "0x3FEEB851E0000000" || invB != mL)
			continue;
		const size_t blk = fnLines[i].blockId;
		if (willEmitAlbedoStage && (!BlockDominates(cfgSuccs, albedoSpliceBlockId, blk) ||
			(blk == albedoSpliceBlockId && i <= albedoSpliceLineIdx)))
			continue;
		std::array<std::string, 3> cand{};
		size_t firstMulLine = SIZE_MAX;
		int found = 0;
		const size_t scanEnd = (std::min)(fnLines.size(), i + 10);
		for (size_t j = i + 2; j < scanEnd && found < 3; ++j) {
			if (fnLines[j].blockId != blk)
				break;
			std::string_view dl, dr;
			std::string da, db;
			if (!TryParseSsaAssign(fnLines[j].raw, dl, dr) || !TryParseBinaryFloatOp(dr, "fmul", da, db))
				continue;
			if (db == invL && !da.empty() && da[0] == '%') {
				if (firstMulLine == SIZE_MAX) firstMulLine = j;
				cand[found++] = da;
			} else if (da == invL && !db.empty() && db[0] == '%') {
				if (firstMulLine == SIZE_MAX) firstMulLine = j;
				cand[found++] = db;
			}
		}
		if (found == 3 && cand[0] != cand[1] && cand[1] != cand[2] && cand[0] != cand[2] &&
			firstMulLine != SIZE_MAX) {
			const size_t candidateAnchor =
				(ssaDominatesPoint(cand[0], blk, i, true) &&
				 ssaDominatesPoint(cand[1], blk, i, true) &&
				 ssaDominatesPoint(cand[2], blk, i, true)) ? i : firstMulLine;
			if (ssaDominatesPoint(cand[0], blk, candidateAnchor, true) &&
				ssaDominatesPoint(cand[1], blk, candidateAnchor, true) &&
				ssaDominatesPoint(cand[2], blk, candidateAnchor, true)) {
				hasToonPaint = true;
				paintLineIdx = candidateAnchor;
				paintBlockId = blk;
				paintRgb = cand;
				break;
			}
		}
	}

	// Anchor D: ToonRim (SV_Target1.rgb <- optional FMin(x, 1.0) <- fmul(sqrt(...), 0.20))
	bool hasToonRim = false;
	size_t rimSpliceLineIdx = SIZE_MAX;
	size_t rimBlockId = 0;
	std::array<std::string, 3> rimRgb{};
	if (target1Sig.has_value()) {
		for (const auto &[blkId, grp] : storesByBlock) {
			std::array<std::string, 3> stored{};
			uint8_t mask = 0;
			for (const auto &s : grp) {
				if (s.sigId == *target1Sig && s.col < 3u) {
					stored[s.col] = s.valueToken;
					mask |= static_cast<uint8_t>(1u << s.col);
				}
			}
			if (mask != 0x7u)
				continue;
			std::array<std::string, 3> candR{};
			size_t maxDef = 0;
			bool okRim = true;
			for (int c = 0; c < 3; ++c) {
				std::string tok = stored[c];
				auto dIt = ssaDefLine.find(tok);
				if (dIt == ssaDefLine.end()) { okRim = false; break; }
				std::string_view dl, dr;
				if (!TryParseSsaAssign(fnLines[dIt->second].raw, dl, dr)) { okRim = false; break; }
				// Unwrap optional FMin(r, 1.0)
				static constexpr std::string_view kFMin = "call float @dx.op.binary.f32(i32 36,";
				if (dr.starts_with(kFMin)) {
					std::string_view args = dr.substr(kFMin.size());
					const size_t rp = args.find(')');
					if (rp != std::string_view::npos) {
						args = args.substr(0, rp);
						const size_t comma = args.find(',');
						if (comma != std::string_view::npos) {
							std::string_view a = Trim(args.substr(0, comma));
							std::string_view b = Trim(args.substr(comma + 1));
							if (a.starts_with("float ") && b.starts_with("float ")) {
								a = Trim(a.substr(6));
								b = Trim(b.substr(6));
								if (b == "1.000000e+00") tok.assign(a);
								else if (a == "1.000000e+00") tok.assign(b);
								dIt = ssaDefLine.find(tok);
								if (dIt == ssaDefLine.end() || !TryParseSsaAssign(fnLines[dIt->second].raw, dl, dr)) {
									okRim = false;
									break;
								}
							}
						}
					}
				}
				std::string fa, fb;
				if (!TryParseBinaryFloatOp(dr, "fmul", fa, fb)) { okRim = false; break; }
				std::string sqTok;
				if (fb == "0x3FC99999A0000000") sqTok = fa;
				else if (fa == "0x3FC99999A0000000") sqTok = fb;
				else { okRim = false; break; }
				const auto sqIt = ssaDefLine.find(sqTok);
				if (sqIt == ssaDefLine.end() ||
					fnLines[sqIt->second].raw.find("@dx.op.unary.f32(i32 24,") == std::string::npos) {
					okRim = false;
					break;
				}
				if (fnLines[dIt->second].blockId != blkId) { okRim = false; break; }
				candR[c] = tok;
				maxDef = (std::max)(maxDef, dIt->second);
			}
			if (okRim) {
				hasToonRim = true;
				rimSpliceLineIdx = maxDef;
				rimBlockId = blkId;
				rimRgb = candR;
				break;
			}
		}
	}

	// Anchor E: ToonMrtO2W (SV_Target2.w storeOutput)
	bool hasToonMrtO2W = false;
	size_t o2wStoreLineIdx = SIZE_MAX;
	size_t o2wBlockId = 0;
	std::string o2wValToken;
	if (target2Sig.has_value()) {
		for (const auto &s : allStores) {
			if (s.sigId == *target2Sig && s.col == 3u) {
				hasToonMrtO2W = true;
				o2wStoreLineIdx = s.lineIdx;
				o2wBlockId = s.blockId;
				o2wValToken = s.valueToken;
				break;
			}
		}
	}

	// Anchor F: OutlineMain (guard: outline name OR (TEXCOORD1 && !celShade && !t3..t6))
	const bool allowOutline = isOutlineHostName || (tex1Sig.has_value() && !hasCelShade && !hasMainToonTbnChain);
	std::vector<HostOutlineExitBlock> outlineExits;
	if (allowOutline && target0Sig.has_value()) {
		for (const auto &[blkId, grp] : storesByBlock) {
			HostOutlineExitBlock ex{};
			ex.blockId = blkId;
			uint8_t mask0 = 0;
			for (const auto &s : grp) {
				if (s.sigId == *target0Sig && s.col < 3u) {
					ex.t0Rgb[s.col] = &s;
					mask0 |= static_cast<uint8_t>(1u << s.col);
					ex.firstStoreLineIdx = (std::min)(ex.firstStoreLineIdx, s.lineIdx);
				} else if (target1Sig.has_value() && s.sigId == *target1Sig && s.col == 3u) {
					ex.t1W = &s;
					ex.firstStoreLineIdx = (std::min)(ex.firstStoreLineIdx, s.lineIdx);
				}
			}
			if (mask0 == 0x7u &&
				ssaDominatesPoint(ex.t0Rgb[0]->valueToken, blkId, ex.firstStoreLineIdx, true) &&
				ssaDominatesPoint(ex.t0Rgb[1]->valueToken, blkId, ex.firstStoreLineIdx, true) &&
				ssaDominatesPoint(ex.t0Rgb[2]->valueToken, blkId, ex.firstStoreLineIdx, true) &&
				(!ex.t1W || ssaDominatesPoint(ex.t1W->valueToken, blkId, ex.firstStoreLineIdx, true))) {
				outlineExits.push_back(ex);
			}
		}
	}

	// 6. Match requested stages to anchors (respecting optional=1)
	std::vector<PlannedSplice> planned;
	size_t nextStageIdx = 0;
	bool albedoMatched = false;

	const auto makeCommonInputs = [&](size_t blkId, size_t lineIdx) {
		StageInputBindings in{};
		in.uv01 = uv01;
		if (willEmitAlbedoStage && BlockDominates(cfgSuccs, albedoSpliceBlockId, blkId) &&
			(albedoSpliceBlockId != blkId || lineIdx >= albedoSpliceLineIdx)) {
			in.norm = { hostN[0], hostN[1], hostN[2], "0.000000e+00" };
			in.view = { hostV[0], hostV[1], hostV[2], "0.000000e+00" };
			in.light = { hostL[0], hostL[1], hostL[2], "0.000000e+00" };
		} else {
			if (hasN && !synthesizeNFromGeom && BlockDominates(cfgSuccs, nBlockId, blkId) &&
				(nBlockId != blkId || nReadyLineIdx <= lineIdx)) {
				in.norm = { hostN[0], hostN[1], hostN[2], "0.000000e+00" };
			}
			if (hasV && useExistingV && BlockDominates(cfgSuccs, vBlockId, blkId) &&
				(vBlockId != blkId || vReadyLineIdx <= lineIdx)) {
				in.view = { hostV[0], hostV[1], hostV[2], "0.000000e+00" };
			}
			if (hasRealL &&
				ssaDominatesPoint(hostL[0], blkId, lineIdx, true) &&
				ssaDominatesPoint(hostL[1], blkId, lineIdx, true) &&
				ssaDominatesPoint(hostL[2], blkId, lineIdx, true)) {
				in.light = { hostL[0], hostL[1], hostL[2], "0.000000e+00" };
			}
		}
		return in;
	};

	for (size_t i = 0; i < epilogue.inlineStages.size(); ++i) {
		const auto &st = epilogue.inlineStages[i];
		const auto &mod = parsedStages[i];

		switch (st.kind) {
		case DX12DxilInlineStageKind::ToonAlbedo:
			if (!hasToonAlbedo) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required toon_albedo anchor not found in host PS";
					return false;
				}
				continue;
			}
			{
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = albedoSpliceLineIdx;
				ps.anchorBlockId = albedoSpliceBlockId;
				ps.insertBefore = false;
				ps.mod = &mod;
				ps.inputs.uv01 = uv01;
				ps.inputs.norm = { hostN[0], hostN[1], hostN[2], "0.000000e+00" };
				ps.inputs.view = { hostV[0], hostV[1], hostV[2], "0.000000e+00" };
				ps.inputs.light = { hostL[0], hostL[1], hostL[2], "0.000000e+00" };
				ps.inputs.val0 = { dregRgb[0], dregRgb[1], dregRgb[2], "1.000000e+00" };
				ps.prefixSetupCode = albedoNvSetup;
				ps.out0Rewrites = { { dregRgb[0], 0 }, { dregRgb[1], 1 }, { dregRgb[2], 2 } };
				ps.exportsCarry = true;
				planned.push_back(std::move(ps));
				albedoMatched = true;
			}
			break;

		case DX12DxilInlineStageKind::ToonCelShade:
			if (!hasCelShade || (hasToonAlbedo && (!BlockDominates(cfgSuccs, albedoSpliceBlockId, shadeBlockId) ||
				(shadeBlockId == albedoSpliceBlockId && shadeDefLine <= albedoSpliceLineIdx)))) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required toon_cel_shade anchor not found in host PS";
					return false;
				}
				continue;
			}
			{
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = shadeDefLine;
				ps.anchorBlockId = shadeBlockId;
				ps.insertBefore = false;
				ps.mod = &mod;
				ps.inputs = makeCommonInputs(shadeBlockId, shadeDefLine);
				ps.inputs.val0 = { shadeSsa, "0.000000e+00", "0.000000e+00", "0.000000e+00" };
				ps.out0Rewrites = { { shadeSsa, 0 } };
				planned.push_back(std::move(ps));
			}
			break;

		case DX12DxilInlineStageKind::ToonPaint:
			if (!hasToonPaint) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required toon_paint anchor not found in host PS";
					return false;
				}
				continue;
			}
			{
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = paintLineIdx;
				ps.anchorBlockId = paintBlockId;
				ps.insertBefore = true;
				ps.mod = &mod;
				ps.inputs = makeCommonInputs(paintBlockId, paintLineIdx);
				ps.inputs.val0 = { paintRgb[0], paintRgb[1], paintRgb[2], "0.000000e+00" };
				ps.out0Rewrites = { { paintRgb[0], 0 }, { paintRgb[1], 1 }, { paintRgb[2], 2 } };
				planned.push_back(std::move(ps));
			}
			break;

		case DX12DxilInlineStageKind::ToonRim:
			if (!hasToonRim) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required toon_rim anchor not found in host PS";
					return false;
				}
				continue;
			}
			{
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = rimSpliceLineIdx;
				ps.anchorBlockId = rimBlockId;
				ps.insertBefore = false;
				ps.mod = &mod;
				ps.inputs = makeCommonInputs(rimBlockId, rimSpliceLineIdx);
				ps.inputs.val0 = { rimRgb[0], rimRgb[1], rimRgb[2], "0.000000e+00" };
				ps.out0Rewrites = { { rimRgb[0], 0 }, { rimRgb[1], 1 }, { rimRgb[2], 2 } };
				planned.push_back(std::move(ps));
			}
			break;

		case DX12DxilInlineStageKind::ToonMrtO2W:
			if (!hasToonMrtO2W) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required toon_mrt_o2w anchor not found in host PS";
					return false;
				}
				continue;
			}
			{
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = o2wStoreLineIdx;
				ps.anchorBlockId = o2wBlockId;
				ps.insertBefore = true;
				ps.mod = &mod;
				ps.inputs = makeCommonInputs(o2wBlockId, o2wStoreLineIdx);
				ps.inputs.val0 = { o2wValToken, "0.000000e+00", "0.000000e+00", "0.000000e+00" };
				ps.storeValRewrites = { { o2wStoreLineIdx, 0 } };
				planned.push_back(std::move(ps));
			}
			break;

		case DX12DxilInlineStageKind::OutlineMain:
			if (outlineExits.empty()) {
				if (!st.optional) {
					diagnostics = "PB_DXIL_INLINE_V2: required outline_main anchor not found in host PS";
					return false;
				}
				continue;
			}
			for (const auto &ex : outlineExits) {
				PlannedSplice ps{};
				ps.stageOrder = nextStageIdx++;
				ps.kind = st.kind;
				ps.anchorLineIdx = ex.firstStoreLineIdx;
				ps.anchorBlockId = ex.blockId;
				ps.insertBefore = true;
				ps.mod = &mod;
				ps.inputs.uv01 = uv01;
				ps.inputs.val0 = {
					ex.t0Rgb[0]->valueToken,
					ex.t0Rgb[1]->valueToken,
					ex.t0Rgb[2]->valueToken,
					ex.t1W ? ex.t1W->valueToken : std::string("0.000000e+00")
				};
				ps.storeValRewrites = {
					{ ex.t0Rgb[0]->lineIdx, 0 },
					{ ex.t0Rgb[1]->lineIdx, 1 },
					{ ex.t0Rgb[2]->lineIdx, 2 },
				};
				if (ex.t1W)
					ps.storeValRewrites.push_back({ ex.t1W->lineIdx, 3 });
				planned.push_back(std::move(ps));
			}
			break;
		}
	}

	if (planned.empty()) {
		diagnostics = "PB_DXIL_INLINE_V2: no stages matched host PS";
		return false;
	}

	// Sort splices in ascending host line order so block splitting & label tracking proceed monotonically.
	std::sort(planned.begin(), planned.end(), [](const PlannedSplice &a, const PlannedSplice &b) {
		if (a.anchorLineIdx != b.anchorLineIdx)
			return a.anchorLineIdx < b.anchorLineIdx;
		if (a.insertBefore != b.insertBefore)
			return a.insertBefore;
		return a.stageOrder < b.stageOrder;
	});

	// Recompute IniParams/Aux requirements strictly from matched stages so we never emit unused Root CBV / Aux SRV handles.
	outNeedsIniParams = false;
	outAuxSrvCount = 0u;
	for (const auto &ps : planned) {
		if (ps.mod->usesIniParams)
			outNeedsIniParams = true;
		outAuxSrvCount = (std::max)(outAuxSrvCount, ps.mod->maxAuxSlotUsedPlus1);
	}

	// 7. Build entry handle declarations (%pb_ep_inih_entry, %pb_ep_auxh_<k>) matching DX12DxilPsEpilogue conventions
	const std::string entryIniHandle = "%pb_ep_inih_entry";
	std::string entryHandleCode;
	if (outNeedsIniParams) {
		if (dxilMinor >= 6) {
			entryHandleCode.append(fnEntryIndent)
				.append("%pb_ep_inih_entry_raw = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")
				.append(std::to_string(kPbIniParamsRootCbvReg)).append(", i32 ").append(std::to_string(kPbIniParamsRootCbvReg))
				.append(", i32 ").append(std::to_string(kPbIniParamsRootCbvSpace)).append(", i8 2 }, i32 ")
				.append(std::to_string(kPbIniParamsRootCbvReg)).append(", i1 false)\n");
			entryHandleCode.append(fnEntryIndent).append(entryIniHandle)
				.append(" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %pb_ep_inih_entry_raw, %dx.types.ResourceProperties { i32 13, i32 ")
				.append(std::to_string(kPbIniParamsRootCbvSizeBytes)).append(" })\n");
			needCreateHandleFromBindDecl = true;
		} else {
			uint32_t cbvRange = 0;
			if (!DX12PlanDxilIniParamsRootCbvRangeId(listing, cbvRange)) {
				diagnostics = "PB_DXIL_INLINE_V2: failed to plan IniParams CBV range ID";
				return false;
			}
			entryHandleCode.append(fnEntryIndent).append(entryIniHandle)
				.append(" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 ")
				.append(std::to_string(cbvRange)).append(", i32 ")
				.append(std::to_string(kPbIniParamsRootCbvReg)).append(", i1 false)\n");
			needCreateHandleDecl = true;
		}
	}

	std::vector<std::string> entryAuxHandles;
	if (outAuxSrvCount > 0u) {
		entryAuxHandles.resize(outAuxSrvCount);
		std::vector<uint32_t> auxRangeIds;
		if (dxilMinor < 6 && !DX12PlanDxilAuxSrvRangeIds(listing, outAuxSrvCount, auxRangeIds)) {
			diagnostics = "PB_DXIL_INLINE_V2: failed to plan Aux SRV range IDs";
			return false;
		}
		for (uint32_t k = 0; k < outAuxSrvCount; ++k) {
			entryAuxHandles[k] = "%pb_ep_auxh_" + std::to_string(k);
			const std::string regStr = std::to_string(k);
			if (dxilMinor >= 6) {
				entryHandleCode.append(fnEntryIndent).append("%pb_ep_auxh_raw_").append(regStr)
					.append(" = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")
					.append(regStr).append(", i32 ").append(regStr).append(", i32 ")
					.append(std::to_string(kPbAuxSrvSpace)).append(", i8 0 }, i32 ")
					.append(regStr).append(", i1 false)\n");
				entryHandleCode.append(fnEntryIndent).append(entryAuxHandles[k])
					.append(" = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %pb_ep_auxh_raw_")
					.append(regStr).append(", %dx.types.ResourceProperties { i32 2, i32 1033 })\n");
				needCreateHandleFromBindDecl = true;
			} else {
				entryHandleCode.append(fnEntryIndent).append(entryAuxHandles[k])
					.append(" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ")
					.append(std::to_string(auxRangeIds[k])).append(", i32 ").append(regStr).append(", i1 false)\n");
				needCreateHandleDecl = true;
			}
		}
	}

	// 8. Emit SESE IR for every matched stage, propagate carries & downstream SSA rewrites, and track block labels
	std::vector<std::string> lineText(fnLines.size());
	for (size_t i = 0; i < fnLines.size(); ++i)
		lineText[i] = fnLines[i].raw;

	std::string allHoistedAllocas;
	std::vector<std::string> finalBlockLabel = origBlockLabel;
	std::map<size_t, std::string> insertBeforeCode;
	std::map<size_t, std::string> insertAfterCode;

	std::array<std::array<std::string, 4>, 3> liveCarry{{
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
		{ "0.000000e+00", "0.000000e+00", "0.000000e+00", "0.000000e+00" },
	}};
	std::unordered_map<std::string, std::string> activeSsaRepl;
	const auto applyActiveRepl = [&](std::string &tok) {
		auto it = activeSsaRepl.find(tok);
		if (it != activeSsaRepl.end())
			tok = it->second;
	};

	for (size_t pIdx = 0; pIdx < planned.size(); ++pIdx) {
		auto &ps = planned[pIdx];
		// Guard: never split above a phi instruction, or in the middle of a block's leading phi group.
		if (ps.insertBefore && fnLines[ps.anchorLineIdx].isPhi) {
			diagnostics = "PB_DXIL_INLINE_V2: refused to split before a phi node";
			return false;
		}
		if (!ps.insertBefore && fnLines[ps.anchorLineIdx].isPhi) {
			while (ps.anchorLineIdx + 1 < fnLines.size() &&
				fnLines[ps.anchorLineIdx + 1].blockId == ps.anchorBlockId &&
				fnLines[ps.anchorLineIdx + 1].isPhi) {
				++ps.anchorLineIdx;
			}
		}
		// Wire live cross-stage carry0..2 if dominated by toon_albedo
		if (albedoMatched && ps.kind != DX12DxilInlineStageKind::ToonAlbedo &&
			BlockDominates(cfgSuccs, albedoSpliceBlockId, ps.anchorBlockId) &&
			(albedoSpliceBlockId != ps.anchorBlockId ||
			 ps.anchorLineIdx > albedoSpliceLineIdx ||
			 (ps.anchorLineIdx == albedoSpliceLineIdx && !ps.insertBefore))) {
			ps.inputs.carry = liveCarry;
		}
		// Forward any prior stage's SSA replacements into this stage's inputs
		for (int c = 0; c < 4; ++c) {
			applyActiveRepl(ps.inputs.val0[c]);
			applyActiveRepl(ps.inputs.norm[c]);
			applyActiveRepl(ps.inputs.view[c]);
			applyActiveRepl(ps.inputs.light[c]);
		}

		EmittedStageResult emitted;
		if (!BuildEmittedStageIr(pIdx, *ps.mod, ps.inputs, entryIniHandle, entryAuxHandles,
			hostS0Handle, fnLines[ps.anchorLineIdx].indent, ps.prefixSetupCode, emitted, diagnostics)) {
			return false;
		}
		allHoistedAllocas.append(emitted.hoistedAllocas);

		if (ps.insertBefore)
			insertBeforeCode[ps.anchorLineIdx].append(emitted.entryBranchAndBody);
		else
			insertAfterCode[ps.anchorLineIdx].append(emitted.entryBranchAndBody);

		// Update current active block label for host phi predecessor fixups
		finalBlockLabel[ps.anchorBlockId] = emitted.contLabel;

		if (ps.exportsCarry) {
			for (int ci = 0; ci < 3; ++ci) {
				if (emitted.carryWritten[ci])
					liveCarry[ci] = emitted.outCarry[ci];
			}
		}

		// Apply targeted storeOutput value replacements
		for (const auto &[storeIdx, outCol] : ps.storeValRewrites) {
			if (!emitted.out0Written[outCol])
				continue;
			ParsedStoreOutput parsedSt{};
			if (TryParseStoreOutputF32(lineText[storeIdx], parsedSt)) {
				lineText[storeIdx].replace(parsedSt.valStartInLine, parsedSt.valLenInLine, emitted.out0[outCol]);
			}
		}

		// Apply downstream SSA use rewrites (after anchorLineIdx in same block, all dominated blocks,
		// and incoming phi values from anchorBlockId in non-dominated merge blocks).
		const size_t rewriteStart = ps.insertBefore ? ps.anchorLineIdx : (ps.anchorLineIdx + 1);
		for (const auto &[oldSsa, outCol] : ps.out0Rewrites) {
			if (!emitted.out0Written[outCol])
				continue;
			const std::string &newTok = emitted.out0[outCol];
			for (size_t u = 0; u < fnLines.size(); ++u) {
				const size_t uBlk = fnLines[u].blockId;
				if (uBlk == ps.anchorBlockId) {
					if (u < rewriteStart)
						continue;
					if (LineUsesSsaToken(lineText[u], oldSsa))
						ReplaceSsaUseOnLine(lineText[u], oldSsa, newTok);
				} else if (BlockDominates(cfgSuccs, ps.anchorBlockId, uBlk)) {
					if (LineUsesSsaToken(lineText[u], oldSsa))
						ReplaceSsaUseOnLine(lineText[u], oldSsa, newTok);
				} else if (fnLines[u].isPhi && LineUsesSsaToken(lineText[u], oldSsa)) {
					ReplacePhiIncomingValueForPred(lineText[u], origBlockLabel[ps.anchorBlockId], oldSsa, newTok);
				}
			}
			activeSsaRepl[oldSsa] = newTok;
		}
	}

	// 9. Update all original host phi instructions for every split basic block
	for (size_t b = 0; b < origBlockLabel.size(); ++b) {
		if (finalBlockLabel[b] == origBlockLabel[b])
			continue;
		for (size_t i = 0; i < fnLines.size(); ++i) {
			if (fnLines[i].isPhi)
				RewritePhiPredecessorLabel(lineText[i], origBlockLabel[b], finalBlockLabel[b]);
		}
	}

	// 10. Reassemble host function body in a single linear pass
	std::string newFnBody;
	newFnBody.reserve(fnCloseLineStart - fnOpenLineEnd + 4096);
	size_t emitStart = 0;
	if (!fnLines.empty() && fnLines[0].isLabelLine) {
		newFnBody.append(lineText[0]).push_back('\n');
		emitStart = 1;
	}
	newFnBody.append(allHoistedAllocas);
	newFnBody.append(entryHandleCode);
	newFnBody.append(entryExtraLoadsAndHandles);
	for (size_t i = emitStart; i < fnLines.size(); ++i) {
		if (const auto ib = insertBeforeCode.find(i); ib != insertBeforeCode.end())
			newFnBody.append(ib->second);
		newFnBody.append(lineText[i]).push_back('\n');
		if (const auto ia = insertAfterCode.find(i); ia != insertAfterCode.end())
			newFnBody.append(ia->second);
	}
	listing.replace(fnOpenLineEnd, fnCloseLineStart - fnOpenLineEnd, newFnBody);

	// Only declare @dx.op.* if actually referenced by the spliced IR (DXIL validator forbids unused external declarations).
	const bool needsCbLoadDecl = (newFnBody.find("@dx.op.cbufferLoadLegacy.f32(") != std::string::npos);
	const bool needsUnaryDecl = (newFnBody.find("@dx.op.unary.f32(") != std::string::npos);
	const bool needsBinaryDecl = (newFnBody.find("@dx.op.binary.f32(") != std::string::npos);
	const bool needsDot3Decl = (newFnBody.find("@dx.op.dot3.f32(") != std::string::npos);

	// 11. Collect all missing @dx.op.* declarations and %dx.types.* definitions
	std::unordered_set<std::string> seenDecls;
	const auto pushDecl = [&](const std::string &d) {
		if (!d.empty() && seenDecls.insert(d).second)
			outDecls.push_back(d);
	};
	if (needsCbLoadDecl) {
		pushDecl("%dx.types.CBufRet.f32 = type { float, float, float, float }");
		pushDecl("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) nounwind readonly");
	}
	if (needsUnaryDecl)
		pushDecl("declare float @dx.op.unary.f32(i32, float) nounwind readnone");
	if (needsBinaryDecl)
		pushDecl("declare float @dx.op.binary.f32(i32, float, float) nounwind readnone");
	if (needsDot3Decl)
		pushDecl("declare float @dx.op.dot3.f32(i32, float, float, float, float, float, float) nounwind readnone");
	if (needLoadInputDecl)
		pushDecl("declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) nounwind readnone");
	if (needCreateHandleDecl)
		pushDecl("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) nounwind readonly");
	if (needCreateHandleFromBindDecl) {
		pushDecl("%dx.types.ResBind = type { i32, i32, i32, i8 }");
		pushDecl("%dx.types.ResourceProperties = type { i32, i32 }");
		pushDecl("declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind readnone");
		pushDecl("declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
	}
	for (const auto &ps : planned) {
		for (const auto &td : ps.mod->typeDecls)
			pushDecl(td);
		for (const auto &fd : ps.mod->funcDecls) {
			if (fd.find("@dx.op.storeOutput.") != std::string::npos ||
				fd.find("@dx.op.loadInput.") != std::string::npos ||
				fd.find("@dx.op.createHandle(") != std::string::npos ||
				fd.find("@dx.op.createHandleFromBinding(") != std::string::npos ||
				fd.find("@dx.op.annotateHandle(") != std::string::npos) {
				continue;
			}
			const size_t at = fd.find("@dx.op.");
			const size_t lp = at == std::string::npos ? std::string::npos : fd.find('(', at);
			if (at != std::string::npos && lp != std::string::npos) {
				const std::string_view callNeedle(fd.data() + at, lp - at + 1);
				if (newFnBody.find(callNeedle) == std::string::npos)
					continue;
			}
			pushDecl(fd);
		}
	}

	return true;
}

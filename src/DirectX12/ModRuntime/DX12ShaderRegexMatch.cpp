#include "DX12ModRuntimeInternal.h"
#include "D3D_Shaders/stdafx.h"
#include "DX12ShaderFixFiles.h"
#include "DX12ShaderFixIndex.h"
#include "DX12ShaderRegexCache.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "ShaderTools/DX12DxilPsEpilogue.h"
#include "ShaderTools/DX12DxilRegexTemps.h"
#include <unordered_set>

namespace {
static_assert(migoto::ShaderRegexTempLimit == D3D12_COMMONSHADER_TEMP_REGISTER_COUNT);

void LogAssembly([[maybe_unused]] const char *format, ...)
{
#if DX12_TIMING_BUILD
	va_list args;
	va_start(args, format);
	DX12DiagLog::FieldsV("DX12ShaderRegex", format, args, false);
	va_end(args);
#endif
}

using Pattern = std::shared_ptr<const migoto::ShaderRegexCode>;
struct ShaderRule {
	uint32_t index;
	Pattern pattern;
	std::shared_ptr<const Bunny::ShaderRegexEdits> edits;
	std::wstring exportName;
};

struct ShaderMatches {
	std::vector<uint32_t> groups;
	std::shared_ptr<const DX12FixedShader> patch;
	std::optional<std::vector<uint32_t>> gameGroups;
};

// Protected by gModLock. Group IDs refer to the current configuration generation.
std::shared_ptr<const DX12ShaderRegexCache> diskCache;
std::unordered_map<UINT64, ShaderMatches> shaderMatches;
std::unordered_set<UINT64> unlinkedRegexShaders;
bool hasPatterns = false;
bool needsFixMatch = false;

struct ShaderMatchWork {
	const char *stage;
	UINT64 hash;
	bool dxil;
	int dxilMinor = 0;
	std::shared_ptr<const DX12ShaderRegexCache> cache;
	DX12DxbcDisassemblyOptions dxbc;
	std::vector<ShaderRule> rules;
	ShaderMatches result;
	bool insertedModuleData = false;
	bool insertedResourceData = false;
};

struct DxilSrvMetadataEntry {
	uint32_t rangeId = 0;
	uint32_t space = 0;
	uint32_t lowerBound = 0;
	uint32_t rangeSize = 0;
	uint32_t resKind = 0;
	bool isIniParamsName = false;
};

struct DxilCbvMetadataEntry {
	uint32_t rangeId = 0;
	uint32_t space = 0;
	uint32_t lowerBound = 0;
	uint32_t rangeSize = 0;
	uint32_t byteSize = 0;
};

void CollectShaderLocked(const char *stage, UINT64 hash, const std::string &model, std::vector<ShaderMatchWork> &work)
{
	if (!hash || model.size() < 6 || shaderMatches.contains(hash) || unlinkedRegexShaders.contains(hash))
		return;
	const bool dxil = model[3] == '6';
	if (!dxil && model[3] != '4' && model[3] != '5')
		return;
	int dxilMinor = 0;
	if (dxil && model.size() >= 6 && model[4] == '_' && model[5] >= '0' && model[5] <= '9') {
		for (size_t i = 5; i < model.size() && model[i] >= '0' && model[i] <= '9'; ++i)
			dxilMinor = dxilMinor * 10 + (model[i] - '0');
	}
	ShaderMatchWork shader{stage, hash, dxil, dxilMinor, diskCache, gShaderFixIndex.dxbc};
	for (const auto &[name, group] : gShaderRegexes) {
		if (!group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model)) {
			// SSA names only take effect in replacements. A temps-only DXIL
			// pattern remains eligible when another group's edit is rejected.
			const bool matchOnly = dxil && group.edits && !group.edits->ChangesBytecode();
			shader.rules.push_back({group.groupIndex, group.pattern, matchOnly ? nullptr : group.edits,
				diskCache && diskCache->ExportsFixed() && group.edits ? group.section : std::wstring{}});
		}
	}
	work.push_back(std::move(shader));
}

std::string_view NextDxilCodeLine(std::string_view &text);

std::string NormalizeDxilDeclaration(std::string_view declaration, bool collapseLines)
{
	std::string normalized;
	while (!declaration.empty()) {
		const auto line = NextDxilCodeLine(declaration);
		if (line.empty())
			continue;
		if (!normalized.empty())
			normalized.push_back(collapseLines ? ' ' : '\n');
		normalized.append(line);
	}
	return normalized;
}

std::string_view TakeDxilMetadataOperand(std::string_view &args)
{
	bool quoted = false;
	int depth = 0;
	for (size_t i = 0; i < args.size(); ++i) {
		const char ch = args[i];
		if (ch == '"') {
			quoted = !quoted;
		} else if (!quoted) {
			if (ch == '{' || ch == '<' || ch == '(' || ch == '[') {
				++depth;
			} else if (ch == '}' || ch == '>' || ch == ')' || ch == ']') {
				if (depth > 0)
					--depth;
			} else if (ch == ',' && depth == 0) {
				const auto token = args.substr(0, i);
				size_t next = i + 1;
				while (next < args.size() && (args[next] == ' ' || args[next] == '\t'))
					++next;
				args.remove_prefix(next);
				return token;
			}
		}
	}
	const auto token = args;
	args = {};
	return token;
}

bool ParseDxilI32Operand(std::string_view token, uint32_t &out)
{
	if (!token.starts_with("i32 "))
		return false;
	token.remove_prefix(4);
	while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
		token.remove_prefix(1);
	if (token.empty())
		return false;
	uint64_t val = 0;
	for (char ch : token) {
		if (ch < '0' || ch > '9')
			return false;
		val = val * 10u + static_cast<uint64_t>(ch - '0');
		if (val > UINT32_MAX)
			return false;
	}
	out = static_cast<uint32_t>(val);
	return true;
}

void ScanDxilMetadataNodes(std::string_view listing,
	std::unordered_map<std::string_view, std::string_view> &nodes, uint32_t &maxMetaId)
{
	nodes.clear();
	maxMetaId = 0;
	std::string_view text = listing;
	while (!text.empty()) {
		const auto end = text.find('\n');
		auto line = text.substr(0, end);
		text.remove_prefix(end == text.npos ? text.size() : end + 1);
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
			line.remove_suffix(1);
		if (!line.starts_with('!') || !line.ends_with('}'))
			continue;
		const auto eq = line.find(" = ");
		if (eq == line.npos)
			continue;
		const auto key = line.substr(0, eq);
		auto rhs = line.substr(eq + 3);
		if (rhs.starts_with("distinct "))
			rhs.remove_prefix(9);
		if (!rhs.starts_with("!{") || !rhs.ends_with('}'))
			continue;
		nodes.emplace(key, rhs.substr(2, rhs.size() - 3));
		if (key.size() > 1 && key[1] >= '0' && key[1] <= '9') {
			uint64_t id = 0;
			bool numeric = true;
			for (size_t i = 1; i < key.size(); ++i) {
				if (key[i] < '0' || key[i] > '9') {
					numeric = false;
					break;
				}
				id = id * 10u + static_cast<uint64_t>(key[i] - '0');
				if (id > UINT32_MAX) {
					numeric = false;
					break;
				}
			}
			if (numeric && static_cast<uint32_t>(id) >= maxMetaId)
				maxMetaId = static_cast<uint32_t>(id) + 1u;
		}
	}
}

void ScanDxilSrvEntries(std::string_view listing, std::vector<DxilSrvMetadataEntry> &entries)
{
	entries.clear();
	std::unordered_map<std::string_view, std::string_view> nodes;
	uint32_t unusedNextId = 0;
	ScanDxilMetadataNodes(listing, nodes, unusedNextId);
	const auto rootIt = nodes.find("!dx.resources");
	if (rootIt == nodes.end())
		return;
	auto rootRef = rootIt->second;
	const auto resTupleId = TakeDxilMetadataOperand(rootRef);
	const auto resTupleIt = nodes.find(resTupleId);
	if (resTupleIt == nodes.end())
		return;
	auto resOps = resTupleIt->second;
	const auto srvListId = TakeDxilMetadataOperand(resOps);
	if (srvListId == "null")
		return;
	const auto srvListIt = nodes.find(srvListId);
	if (srvListIt == nodes.end())
		return;
	auto srvRefs = srvListIt->second;
	while (!srvRefs.empty()) {
		const auto entryId = TakeDxilMetadataOperand(srvRefs);
		const auto entryIt = nodes.find(entryId);
		if (entryIt == nodes.end())
			continue;
		auto rec = entryIt->second;
		const auto opRangeId = TakeDxilMetadataOperand(rec);
		(void)TakeDxilMetadataOperand(rec); // type* undef
		const auto opName = TakeDxilMetadataOperand(rec);
		const auto opSpace = TakeDxilMetadataOperand(rec);
		const auto opLower = TakeDxilMetadataOperand(rec);
		const auto opSize = TakeDxilMetadataOperand(rec);
		const auto opKind = TakeDxilMetadataOperand(rec);
		DxilSrvMetadataEntry item{};
		if (!ParseDxilI32Operand(opRangeId, item.rangeId) ||
			!ParseDxilI32Operand(opSpace, item.space) ||
			!ParseDxilI32Operand(opLower, item.lowerBound) ||
			!ParseDxilI32Operand(opSize, item.rangeSize) ||
			!ParseDxilI32Operand(opKind, item.resKind))
			continue;
		if (opName.size() >= 3 && opName.starts_with("!\"") && opName.ends_with('"')) {
			const auto rawName = opName.substr(2, opName.size() - 3);
			if (rawName.size() == 9 && !_strnicmp(rawName.data(), "IniParams", 9))
				item.isIniParamsName = true;
		}
		entries.push_back(item);
	}
}

void ScanDxilCbvEntries(std::string_view listing, std::vector<DxilCbvMetadataEntry> &entries)
{
	entries.clear();
	std::unordered_map<std::string_view, std::string_view> nodes;
	uint32_t unusedNextId = 0;
	ScanDxilMetadataNodes(listing, nodes, unusedNextId);
	const auto rootIt = nodes.find("!dx.resources");
	if (rootIt == nodes.end())
		return;
	auto rootRef = rootIt->second;
	const auto resTupleId = TakeDxilMetadataOperand(rootRef);
	const auto resTupleIt = nodes.find(resTupleId);
	if (resTupleIt == nodes.end())
		return;
	auto resOps = resTupleIt->second;
	(void)TakeDxilMetadataOperand(resOps); // SRVs (operand 0)
	(void)TakeDxilMetadataOperand(resOps); // UAVs (operand 1)
	const auto cbvListId = TakeDxilMetadataOperand(resOps); // CBVs (operand 2)
	if (cbvListId.empty() || cbvListId == "null")
		return;
	const auto cbvListIt = nodes.find(cbvListId);
	if (cbvListIt == nodes.end())
		return;
	auto cbvRefs = cbvListIt->second;
	while (!cbvRefs.empty()) {
		const auto entryId = TakeDxilMetadataOperand(cbvRefs);
		const auto entryIt = nodes.find(entryId);
		if (entryIt == nodes.end())
			continue;
		auto rec = entryIt->second;
		const auto opRangeId = TakeDxilMetadataOperand(rec);
		(void)TakeDxilMetadataOperand(rec); // type* undef
		(void)TakeDxilMetadataOperand(rec); // name
		const auto opSpace = TakeDxilMetadataOperand(rec);
		const auto opLower = TakeDxilMetadataOperand(rec);
		const auto opSize = TakeDxilMetadataOperand(rec);
		const auto opByteSize = TakeDxilMetadataOperand(rec);
		DxilCbvMetadataEntry item{};
		if (!ParseDxilI32Operand(opRangeId, item.rangeId) ||
			!ParseDxilI32Operand(opSpace, item.space) ||
			!ParseDxilI32Operand(opLower, item.lowerBound) ||
			!ParseDxilI32Operand(opSize, item.rangeSize) ||
			!ParseDxilI32Operand(opByteSize, item.byteSize))
			continue;
		entries.push_back(item);
	}
}

void PlanDxilResourceRangeIds(std::string_view listing, const std::vector<std::string> &declarations,
	int configuredIniParamsRegister, uint32_t &primaryId, bool &hasPrimary, std::map<uint32_t, uint32_t> &byReg)
{
	primaryId = 0;
	hasPrimary = false;
	byReg.clear();
	std::vector<DxilSrvMetadataEntry> entries;
	ScanDxilSrvEntries(listing, entries);
	uint32_t nextRangeId = 0;
	for (const auto &e : entries) {
		if (e.rangeId >= nextRangeId)
			nextRangeId = e.rangeId + 1u;
		if (e.space == 0 && e.rangeSize == 1) {
			byReg.emplace(e.lowerBound, e.rangeId);
			if (!hasPrimary && (e.resKind == 1u || e.resKind == 10u) &&
				(e.isIniParamsName || (configuredIniParamsRegister >= 0 &&
				 e.lowerBound == static_cast<uint32_t>(configuredIniParamsRegister)))) {
				primaryId = e.rangeId;
				hasPrimary = true;
			}
		}
	}
	bool setFromDecl = false;
	for (std::string_view decl : declarations) {
		Bunny::ShaderRegexResourceDecl parsed{};
		if (!Bunny::ShaderRegexEdits::ParseSharedIniParamsResourceDecl(decl, &parsed))
			continue;
		uint32_t assigned = 0;
		bool foundExisting = false;
		for (const auto &e : entries) {
			if (e.space == 0 && e.lowerBound == parsed.reg && e.rangeSize == 1) {
				assigned = e.rangeId;
				foundExisting = true;
				break;
			}
		}
		if (!foundExisting) {
			assigned = nextRangeId++;
			entries.push_back({assigned, 0u, parsed.reg, 1u, parsed.isBuffer ? 10u : 1u, true});
		}
		byReg[parsed.reg] = assigned;
		if (!setFromDecl) {
			primaryId = assigned;
			hasPrimary = true;
			setFromDecl = true;
		}
	}
}

std::string ExpandDxilResourcePlaceholders(std::string_view replacement, const migoto::ShaderRegexCode *pattern,
	uint32_t primaryId, bool hasPrimary, const std::map<uint32_t, uint32_t> &byReg)
{
	if (!hasPrimary && byReg.empty())
		return std::string(replacement);
	std::string out;
	out.reserve(replacement.size());
	size_t cursor = 0;
	bool quoted = false;
	for (size_t i = 0; i < replacement.size();) {
		const char ch = replacement[i++];
		if (quoted) {
			if (ch == '\\' && replacement.substr(i, 1) == "E") {
				quoted = false;
				++i;
			}
			continue;
		}
		if (ch == '\\' && i < replacement.size()) {
			quoted = replacement[i++] == 'Q';
			continue;
		}
		if (ch != '$' || i == replacement.size())
			continue;
		if (replacement[i] == '$') {
			++i;
			continue;
		}
		const size_t start = i - 1;
		const bool braced = replacement[i] == '{';
		const size_t nameStart = i + (braced ? 1u : 0u);
		auto end = braced ? replacement.find('}', nameStart) :
			replacement.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_", nameStart);
		if (end == replacement.npos)
			end = replacement.size();
		if (end == nameStart || (braced && end == replacement.size()))
			continue;
		const auto name = replacement.substr(nameStart, end - nameStart);
		std::optional<uint32_t> resolved;
		if (name == "iniparams_id" && hasPrimary) {
			if (!pattern || !migoto::ShaderRegexHasNamedGroup(pattern, "iniparams_id"))
				resolved = primaryId;
		} else if (name.starts_with("srv_t") && name.ends_with("_id") && name.size() > 8) {
			const auto numStr = name.substr(5, name.size() - 8);
			uint64_t reg = 0;
			bool ok = !numStr.empty();
			for (char c : numStr) {
				if (c < '0' || c > '9') {
					ok = false;
					break;
				}
				reg = reg * 10u + static_cast<uint64_t>(c - '0');
				if (reg > UINT32_MAX) {
					ok = false;
					break;
				}
			}
			if (ok) {
				const auto it = byReg.find(static_cast<uint32_t>(reg));
				if (it != byReg.end() &&
					(!pattern || !migoto::ShaderRegexHasNamedGroup(pattern, std::string(name).c_str())))
					resolved = it->second;
			}
		}
		if (resolved) {
			out.append(replacement.substr(cursor, start - cursor));
			out.append(std::to_string(*resolved));
			i = end + (braced ? 1u : 0u);
			cursor = i;
		}
	}
	out.append(replacement.substr(cursor));
	return out;
}

bool FindMetadataDefLine(const std::string &listing, std::string_view nodeId, size_t &lineStart, size_t &lineEnd)
{
	const std::string prefix = std::string(nodeId) + " = ";
	size_t pos = 0;
	while (pos < listing.size()) {
		const size_t end = listing.find('\n', pos);
		const size_t eol = end == std::string::npos ? listing.size() : end;
		if (eol - pos >= prefix.size() && listing.compare(pos, prefix.size(), prefix) == 0) {
			lineStart = pos;
			lineEnd = eol;
			return true;
		}
		if (end == std::string::npos)
			break;
		pos = end + 1;
	}
	return false;
}

bool InjectDxilResourceDeclarations(std::string &listing,
	const std::vector<Bunny::ShaderRegexResourceDecl> &resDecls, int dxilMinor)
{
	if (resDecls.empty())
		return false;
	std::unordered_set<std::string> definedTypes;
	std::unordered_set<std::string> declaredFuncs;
	std::string_view scan = listing;
	size_t typeInsertion = 0;
	bool inPreamble = true;
	while (!scan.empty()) {
		const auto line = NextDxilCodeLine(scan);
		if (Bunny::ShaderRegexEdits::IsDxilNamedType(line)) {
			const auto eq = line.find('=');
			if (eq != line.npos) {
				auto typeName = line.substr(0, eq);
				while (!typeName.empty() && (typeName.back() == ' ' || typeName.back() == '\t'))
					typeName.remove_suffix(1);
				definedTypes.emplace(typeName);
			}
		} else if (line.starts_with("declare ") || line.starts_with("declare\t")) {
			const auto at = line.find('@');
			const auto lp = at == line.npos ? line.npos : line.find('(', at);
			if (at != line.npos && lp != line.npos)
				declaredFuncs.emplace(line.substr(at, lp - at));
		}
		if (inPreamble) {
			inPreamble = line.starts_with("target ") || line.starts_with("source_filename ") ||
				Bunny::ShaderRegexEdits::IsDxilNamedType(line);
			if (inPreamble)
				typeInsertion = listing.size() - scan.size();
		}
	}

	bool needTex1D = false;
	bool needBuffer = false;
	for (const auto &d : resDecls) {
		needTex1D |= !d.isBuffer;
		needBuffer |= d.isBuffer;
	}

	std::string addedTypes;
	const auto ensureType = [&](std::string_view name, std::string_view fullDecl) {
		if (definedTypes.insert(std::string(name)).second)
			addedTypes.append(fullDecl).push_back('\n');
	};
	ensureType("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
	if (dxilMinor >= 6) {
		ensureType("%dx.types.ResBind", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
		ensureType("%dx.types.ResourceProperties", "%dx.types.ResourceProperties = type { i32, i32 }");
	}
	ensureType("%dx.types.ResRet.f32", "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }");
	if (needTex1D) {
		ensureType("%\"class.Texture1D<vector<float, 4> >\"",
			"%\"class.Texture1D<vector<float, 4> >\" = type { <4 x float>, %\"class.Texture1D<vector<float, 4> >::mips_type\" }");
		ensureType("%\"class.Texture1D<vector<float, 4> >::mips_type\"",
			"%\"class.Texture1D<vector<float, 4> >::mips_type\" = type { i32 }");
	}
	if (needBuffer) {
		ensureType("%\"class.Buffer<vector<float, 4> >\"",
			"%\"class.Buffer<vector<float, 4> >\" = type { <4 x float> }");
	}

	std::string addedFuncs;
	const auto ensureFunc = [&](std::string_view symbol, std::string_view fullDecl) {
		if (declaredFuncs.insert(std::string(symbol)).second)
			addedFuncs.append(fullDecl).push_back('\n');
	};
	if (dxilMinor >= 6) {
		ensureFunc("@dx.op.createHandleFromBinding",
			"declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind readnone");
		ensureFunc("@dx.op.annotateHandle",
			"declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
	} else {
		ensureFunc("@dx.op.createHandle",
			"declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) nounwind readonly");
	}
	if (needTex1D) {
		ensureFunc("@dx.op.textureLoad.f32",
			"declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) nounwind readonly");
	}
	if (needBuffer) {
		ensureFunc("@dx.op.bufferLoad.f32",
			"declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32) nounwind readonly");
	}

	if (!addedTypes.empty())
		listing.insert(typeInsertion, addedTypes);

	std::unordered_map<std::string_view, std::string_view> nodes;
	uint32_t nextMetaId = 0;
	ScanDxilMetadataNodes(listing, nodes, nextMetaId);
	std::vector<DxilSrvMetadataEntry> existingSrvs;
	ScanDxilSrvEntries(listing, existingSrvs);
	uint32_t nextRangeId = 0;
	for (const auto &e : existingSrvs) {
		if (e.rangeId >= nextRangeId)
			nextRangeId = e.rangeId + 1u;
	}

	std::vector<std::pair<uint32_t, Bunny::ShaderRegexResourceDecl>> toAdd;
	for (const auto &decl : resDecls) {
		const bool alreadyPresent = std::ranges::any_of(existingSrvs, [&](const DxilSrvMetadataEntry &e) {
			return e.space == 0 && e.lowerBound == decl.reg && e.rangeSize == 1;
		});
		if (alreadyPresent)
			continue;
		const uint32_t rangeId = nextRangeId++;
		existingSrvs.push_back({rangeId, 0u, decl.reg, 1u, decl.isBuffer ? 10u : 1u, true});
		toAdd.push_back({rangeId, decl});
	}

	std::string appendedMeta;
	if (!toAdd.empty()) {
		std::vector<uint32_t> addedNodeIds;
		addedNodeIds.reserve(toAdd.size());
		const uint32_t propsId = nextMetaId++;
		for (const auto &[rangeId, decl] : toAdd) {
			const uint32_t entryId = nextMetaId++;
			addedNodeIds.push_back(entryId);
			appendedMeta.append("!").append(std::to_string(entryId)).append(" = !{i32 ")
				.append(std::to_string(rangeId)).append(", ")
				.append(decl.isBuffer ? "%\"class.Buffer<vector<float, 4> >\"* undef" :
					"%\"class.Texture1D<vector<float, 4> >\"* undef")
				.append(", !\"IniParams\", i32 0, i32 ").append(std::to_string(decl.reg))
				.append(", i32 1, i32 ").append(decl.isBuffer ? "10" : "1")
				.append(", i32 0, !").append(std::to_string(propsId)).append("}\n");
		}
		appendedMeta.append("!").append(std::to_string(propsId)).append(" = !{i32 0, i32 9}\n");

		std::string addedRefList;
		for (size_t i = 0; i < addedNodeIds.size(); ++i) {
			if (i > 0)
				addedRefList.append(", ");
			addedRefList.append("!").append(std::to_string(addedNodeIds[i]));
		}

		const auto rootIt = nodes.find("!dx.resources");
		if (rootIt == nodes.end()) {
			const uint32_t resRootId = nextMetaId++;
			const uint32_t srvListId = nextMetaId++;
			std::string epRefs;
			if (const auto epIt = nodes.find("!dx.entryPoints"); epIt != nodes.end())
				epRefs = std::string(epIt->second);
			// Link the newly created !dx.resources tuple into each entry point metadata tuple (operand 3).
			std::string_view epView = epRefs;
			while (!epView.empty()) {
				const auto epNodeId = TakeDxilMetadataOperand(epView);
				size_t ls = 0, le = 0;
				if (!FindMetadataDefLine(listing, epNodeId, ls, le))
					continue;
				std::string line = listing.substr(ls, le - ls);
				const bool hasCr = !line.empty() && line.back() == '\r';
				if (hasCr)
					line.pop_back();
				const auto open = line.find("!{");
				const auto close = line.rfind('}');
				if (open == std::string::npos || close == std::string::npos || close <= open + 2)
					continue;
				std::string_view body(line.data() + open + 2, close - open - 2);
				std::vector<std::string> ops;
				while (!body.empty())
					ops.emplace_back(TakeDxilMetadataOperand(body));
				if (ops.size() >= 4 && ops[3] == "null") {
					ops[3] = "!" + std::to_string(resRootId);
					std::string rebuilt = line.substr(0, open + 2);
					for (size_t k = 0; k < ops.size(); ++k) {
						if (k > 0)
							rebuilt.append(", ");
						rebuilt.append(ops[k]);
					}
					rebuilt.push_back('}');
					if (hasCr)
						rebuilt.push_back('\r');
					listing.replace(ls, le - ls, rebuilt);
				}
			}
			std::string newRootMeta;
			newRootMeta.append("!dx.resources = !{!").append(std::to_string(resRootId)).append("}\n");
			newRootMeta.append("!").append(std::to_string(resRootId))
				.append(" = !{!").append(std::to_string(srvListId)).append(", null, null, null}\n");
			newRootMeta.append("!").append(std::to_string(srvListId))
				.append(" = !{").append(addedRefList).append("}\n");
			appendedMeta.insert(0, newRootMeta);
		} else {
			std::string rootRefStr(rootIt->second);
			std::string_view rootRefView = rootRefStr;
			const std::string resTupleId(TakeDxilMetadataOperand(rootRefView));
			std::string srvListIdStr;
			if (const auto resTupleIt = nodes.find(resTupleId); resTupleIt != nodes.end()) {
				std::string_view resOps = resTupleIt->second;
				srvListIdStr = std::string(TakeDxilMetadataOperand(resOps));
			}
			if (srvListIdStr == "null") {
				const uint32_t srvListId = nextMetaId++;
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, resTupleId, ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const auto open = line.find("!{");
					if (open != std::string::npos) {
						const auto nullPos = line.find("null", open + 2);
						if (nullPos != std::string::npos) {
							line.replace(nullPos, 4, "!" + std::to_string(srvListId));
							listing.replace(ls, le - ls, line);
						}
					}
				}
				std::string newListLine = "!" + std::to_string(srvListId) + " = !{" + addedRefList + "}\n";
				appendedMeta.insert(0, newListLine);
			} else if (!srvListIdStr.empty()) {
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, srvListIdStr, ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const auto open = line.find("!{");
					const auto close = line.rfind('}');
					if (open != std::string::npos && close != std::string::npos && close >= open + 2) {
						std::string_view inside(line.data() + open + 2, close - open - 2);
						const bool emptyInside = inside.find_first_not_of(" \t") == std::string_view::npos;
						line.insert(close, emptyInside ? addedRefList : (", " + addedRefList));
						listing.replace(ls, le - ls, line);
					}
				}
			}
		}
	}

	if (!addedFuncs.empty() || !appendedMeta.empty()) {
		if (!listing.empty() && listing.back() != '\n')
			listing.push_back('\n');
		listing.append(addedFuncs).append(appendedMeta);
	}
	return !addedTypes.empty() || !addedFuncs.empty() || !appendedMeta.empty();
}

bool InsertDxilDeclarations(std::string &listing, const std::vector<std::string> &declarations,
	int dxilMinor, bool &insertedResources)
{
	auto extractDeclareSignature = [](std::string_view line) -> std::string_view {
		if (!line.starts_with("declare ") && !line.starts_with("declare\t"))
			return {};
		const auto at = line.find('@');
		if (at == std::string_view::npos)
			return {};
		const auto lp = line.find('(', at);
		const auto rp = lp == std::string_view::npos ? std::string_view::npos : line.find(')', lp);
		if (rp == std::string_view::npos)
			return {};
		return line.substr(0, rp + 1);
	};
	std::unordered_set<std::string> present;
	std::unordered_set<std::string> declaredFuncSigs;
	std::string_view source = listing;
	size_t typeInsertion = 0;
	bool inPreamble = true;
	while (!source.empty()) {
		const auto line = NextDxilCodeLine(source);
		if (Bunny::ShaderRegexEdits::IsDxilDeclaration(line))
			present.emplace(line);
		if (const auto sig = extractDeclareSignature(line); !sig.empty())
			declaredFuncSigs.emplace(sig);
		if (inPreamble) {
			inPreamble = line.starts_with("target ") || line.starts_with("source_filename ") ||
				Bunny::ShaderRegexEdits::IsDxilNamedType(line);
			if (inPreamble)
				typeInsertion = listing.size() - source.size();
		}
	}
	// Aggregates must be sized before instructions like getelementptr use them.
	// Function prototypes, internal helpers, attribute groups and metadata stay
	// at the end, visible there to subsequent regex groups.
	std::string types, variables, functions, attributes, metadata;
	std::vector<Bunny::ShaderRegexResourceDecl> resourceDecls;
	for (std::string_view declaration : declarations) {
		Bunny::ShaderRegexResourceDecl parsedRes{};
		if (Bunny::ShaderRegexEdits::ParseSharedIniParamsResourceDecl(declaration, &parsedRes)) {
			resourceDecls.push_back(parsedRes);
			continue;
		}
		const bool isType = Bunny::ShaderRegexEdits::IsDxilNamedType(declaration);
		const bool isAttr = Bunny::ShaderRegexEdits::IsDxilAttributeGroup(declaration);
		const bool isVar = !isType && !isAttr && Bunny::ShaderRegexEdits::IsDxilModuleVariable(declaration);
		const bool isMeta = !isType && !isAttr && !isVar && Bunny::ShaderRegexEdits::IsDxilMetadataNode(declaration);
		const std::string normalized = NormalizeDxilDeclaration(declaration, isType || isAttr);
		if (normalized.empty() || !present.insert(normalized).second)
			continue;
		if (isType) {
			types.append(normalized).push_back('\n');
		} else if (isVar) {
			variables.append(normalized).push_back('\n');
		} else if (isAttr) {
			attributes.append(normalized).push_back('\n');
		} else if (isMeta) {
			metadata.append(normalized).push_back('\n');
		} else {
			if (const auto sig = extractDeclareSignature(normalized);
				!sig.empty() && !declaredFuncSigs.emplace(sig).second) {
				continue;
			}
			functions.append(normalized).push_back('\n');
		}
	}
	const bool insertedHeaderData = !types.empty() || !variables.empty();
	const bool insertedTailData = !attributes.empty() || !metadata.empty();
	types.append(variables);
	if (!types.empty())
		listing.insert(typeInsertion, types);
	std::string tail;
	tail.append(functions).append(attributes).append(metadata);
	if (!tail.empty())
		listing.append("\n").append(tail);
	if (!resourceDecls.empty())
		insertedResources |= InjectDxilResourceDeclarations(listing, resourceDecls, dxilMinor);
	return insertedHeaderData || insertedTailData;
}

bool ApplyRule(const ShaderRule &rule, std::string_view original, std::optional<std::string> &edited,
	bool &patched, bool &cacheable, ShaderMatchWork &shader)
{
	const std::string_view current = edited ? std::string_view(*edited) : original;
	const auto *edit = rule.edits.get();
	unsigned count = 0;
	if (!shader.dxil && edit && !edit->temps.empty() && !migoto::ReadShaderRegexTempCount(current, count, LogAssembly))
		return false;
	const bool replace = edit && edit->replacement.has_value();
	if (!replace) {
		const auto rc = migoto::MatchShaderRegex(rule.pattern.get(), current);
		if (rc < 0) {
			cacheable &= rc == -1; // PCRE2_ERROR_NOMATCH
			return false;
		}
	}
	if (!edit || !edit->ChangesBytecode())
		return true;
	if (!edited)
		edited.emplace(original);
	if (replace) {
		std::string expandedReplacement;
		const std::string *replacementText = &*edit->replacement;
		if (shader.dxil && replacementText->find('$') != std::string::npos) {
			uint32_t primaryId = 0;
			bool hasPrimary = false;
			std::map<uint32_t, uint32_t> byReg;
			PlanDxilResourceRangeIds(current, edit->declarations,
				gConfiguredIniParamsRegister.load(std::memory_order_relaxed), primaryId, hasPrimary, byReg);
			if (hasPrimary || !byReg.empty()) {
				expandedReplacement = ExpandDxilResourcePlaceholders(
					*replacementText, rule.pattern.get(), primaryId, hasPrimary, byReg);
				replacementText = &expandedReplacement;
			}
		}
		const int rc = shader.dxil && !edit->temps.empty() ?
			dx12_dxil_regex::ReplaceWithTemps(rule.pattern.get(), *edited, *replacementText, edit->temps) :
			migoto::ReplaceShaderRegexWithTemps(rule.pattern.get(), *edited, *replacementText, edit->temps, count, LogAssembly);
		if (rc <= 0) {
			if (rc < 0) {
				cacheable = false;
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,substitute=%d", shader.stage, shader.hash, rc);
			}
			return false;
		}
	}
	if (shader.dxil) {
		if (!edit->declarations.empty())
			shader.insertedModuleData |= InsertDxilDeclarations(*edited, edit->declarations,
				shader.dxilMinor, shader.insertedResourceData);
		// Even duplicate-only declarations follow the DXIL no-change rollback:
		// edit commands require the successfully assembled replacement to be bound.
		patched = true;
	} else {
		patched |= migoto::FinishShaderRegexGroup(*edited, count, edit->temps.size(), edit->declarations, replace, LogAssembly);
	}
	return true;
}

// DXC re-encodes even an unedited disassembly. A change confined to F9's
// comments must not produce a replacement PSO and link its edit commands.
std::string_view NextDxilCodeLine(std::string_view &text)
{
	while (!text.empty()) {
		const auto end = text.find('\n');
		auto line = text.substr(0, end);
		text.remove_prefix(end == text.npos ? text.size() : end + 1);
		bool quoted = false;
		for (size_t i = 0; i < line.size(); ++i) {
			if (line[i] == '"')
				quoted = !quoted; // LLVM encodes a literal double quote inside a string as \22.
			else if (line[i] == ';' && !quoted) {
				line = line.substr(0, i);
				break;
			}
		}
		const auto first = line.find_first_not_of(" \t\r");
		if (first != line.npos)
			return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
	}
	return {};
}

bool DxilFunctionBodiesEqual(std::string_view a, std::string_view b)
{
	const auto nextBodyLine = [](std::string_view &text, int &depth) -> std::string_view {
		while (!text.empty()) {
			const auto line = NextDxilCodeLine(text);
			if (line.empty())
				return {};
			const bool inFunc = depth > 0 || line.starts_with("define ") || line.starts_with("define\t");
			if (inFunc) {
				depth += Bunny::ShaderRegexEdits::DxilBraceDelta(line);
				if (depth < 0)
					depth = 0;
				return line;
			}
		}
		return {};
	};
	int depthA = 0, depthB = 0;
	for (;;) {
		const auto la = nextBodyLine(a, depthA);
		const auto lb = nextBodyLine(b, depthB);
		if (la != lb)
			return false;
		if (la.empty())
			return true;
	}
}

bool DxilCodeChanged(std::string_view original, std::string_view edited, bool insertedModuleData,
	bool insertedResourceData = false)
{
	if (insertedResourceData && DxilFunctionBodiesEqual(original, edited))
		return false;
	// DXC drops unreferenced types/globals/attributes/metadata but still re-encodes
	// the container. If the original code only gains unused module data, keep the game PSO.
	auto before = NextDxilCodeLine(original);
	while (!edited.empty()) {
		const auto after = NextDxilCodeLine(edited);
		if (after == before)
			before = NextDxilCodeLine(original);
		else if (!insertedModuleData || (!Bunny::ShaderRegexEdits::IsDxilNamedType(after) &&
			!Bunny::ShaderRegexEdits::IsDxilModuleVariable(after) &&
			!Bunny::ShaderRegexEdits::IsDxilAttributeGroup(after) &&
			!Bunny::ShaderRegexEdits::IsDxilMetadataNode(after)))
			return true;
	}
	return !before.empty();
}

bool MatchInstructions(ShaderMatchWork &shader, std::vector<byte_t> &bytes, uint64_t generation)
{
	std::vector<byte_t> assembly;
	Microsoft::WRL::ComPtr<IDxcBlobUtf8> dxil;
	std::string_view original;
	if (shader.dxil) {
		dxil = DX12DisassembleDxil(bytes);
		if (!dxil) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxil_disassembly_failed=1", shader.stage, shader.hash);
			return false;
		}
		original = {dxil->GetStringPointer(), dxil->GetStringLength()};
	} else {
		if (!DX12DisassembleDxbc(bytes, assembly, shader.dxbc)) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxbc_disassembly_failed=1", shader.stage, shader.hash);
			return false;
		}
		original = {reinterpret_cast<const char *>(assembly.data()), assembly.size()};
	}
	const auto modelOnly = shader.result.groups.size();
	std::optional<std::string> edited;
	bool patched = false;
	bool cacheable = true;
	std::wstring exportGroups;
	for (const auto &rule : shader.rules) {
		bool groupPatched = false;
		if (!rule.pattern || !ApplyRule(rule, original, edited, groupPatched, cacheable, shader))
			continue;
		shader.result.groups.push_back(rule.index);
		patched |= groupPatched;
		if (groupPatched && !rule.exportName.empty())
			exportGroups.append(L"[").append(rule.exportName).append(L"]");
	}
	// DX11 exports the actual text submitted to the assembler, including a
	// rejected candidate. This diagnostic is independent of the binary cache.
	if (shader.cache && shader.cache->ExportsFixed())
		shader.cache->ExportCandidate(shader.hash, shader.stage, generation, exportGroups,
			patched ? std::string_view(*edited) : std::string_view{}, shader.dxil);

	if (!patched)
		return cacheable;
	if (shader.dxil) {
		auto gameGroups = std::vector<uint32_t>(shader.result.groups.begin(), shader.result.groups.begin() + modelOnly);
		for (const auto &rule : shader.rules) {
			if (rule.pattern && !rule.edits && migoto::MatchShaderRegex(rule.pattern.get(), original) >= 0)
				gameGroups.push_back(rule.index);
		}
		std::sort(gameGroups.begin(), gameGroups.end());
		if (cacheable && *edited != original &&
			DxilCodeChanged(original, *edited, shader.insertedModuleData, shader.insertedResourceData)) {
			std::string diagnostics;
			const auto result = DX12AssembleDxilReplacement(bytes, *edited, diagnostics, original,
				gConfiguredIniParamsRegister.load(std::memory_order_relaxed));
			if (result) {
				const auto *begin = static_cast<const uint8_t *>(result->GetBufferPointer());
				std::vector<uint8_t> bytecode(begin, begin + result->GetBufferSize());
				if (bytecode != bytes) {
					shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(bytecode), DX12ShaderFixSource::DxilRegex);
					shader.result.gameGroups.emplace(std::move(gameGroups));
					return cacheable;
				}
			} else {
				DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,dxil_patch=%s", shader.stage, shader.hash, diagnostics.c_str());
			}
		}
		// A failed or cancelled sequence of edits runs the game shader. Match-only
		// commands must then see its original text, including groups after the edits.
		shader.result.groups = std::move(gameGroups);
		return false;
	}
	if (*edited == original)
		return cacheable;
	std::vector<char> source(edited->begin(), edited->end());
	std::vector<byte_t> bytecode;
	std::vector<AssemblerParseError> errors;
	try {
		const std::lock_guard lock(gDX12ShaderAssemblyLock);
		const auto hr = AssembleFluganWithSignatureParsing(&source, &bytecode, &errors);
		if (FAILED(hr) || bytecode.empty()) {
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=0x%08lx", shader.stage, shader.hash, hr);
			return false;
		}
	} catch ([[maybe_unused]] const std::exception &error) {
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assemble=%s", shader.stage, shader.hash, error.what());
		return false;
	}
	for ([[maybe_unused]] const auto &error : errors)
		DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,assembler warning=%s", shader.stage, shader.hash, error.what());
	if (bytecode != bytes)
		shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(bytecode), DX12ShaderFixSource::DxbcRegex);
	return cacheable;
}

void ResolveShader(ShaderMatchWork &shader, uint64_t generation)
{
	bool needsAssembly = false;
	for (const auto &rule : shader.rules) {
		if (rule.pattern)
			needsAssembly = true;
		else
			shader.result.groups.push_back(rule.index);
	}
	std::string_view renderer;
	std::vector<byte_t> original;
	bool canReadCache = bool(shader.cache);
	if (shader.cache && shader.dxil) {
		// Model-only SM6 rules need neither the DXC module nor instruction cache files.
		const bool hasReplacement = std::any_of(shader.rules.begin(), shader.rules.end(),
			[](const ShaderRule &rule) { return rule.edits && rule.edits->ChangesBytecode(); });
		if (needsAssembly)
			renderer = DX12DxilDisassemblerVersion();
		if (hasReplacement)
			original = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
		if (renderer.empty() || (hasReplacement && original.empty()))
			canReadCache = false;
	}
	const auto cacheKey = canReadCache ? shader.cache->Key(renderer, original) : std::nullopt;
	if (cacheKey) {
		std::vector<uint32_t> eligible, gameEligible;
		for (const auto &rule : shader.rules) {
			eligible.push_back(rule.index);
			if (!original.empty() && !rule.edits)
				gameEligible.push_back(rule.index);
		}
		DX12ShaderRegexDiskResult record;
		if (shader.cache->Read(shader.hash, shader.stage, *cacheKey, eligible, gameEligible, record) &&
			(record.bytecode.empty() || !shader.dxil ||
			 DX12ValidateCachedDxilReplacement(original, record.bytecode,
				gConfiguredIniParamsRegister.load(std::memory_order_relaxed)))) {
			if (!record.bytecode.empty()) {
				if (shader.dxil)
					shader.result.gameGroups.emplace(std::move(record.gameGroups));
				shader.result.patch = std::make_shared<DX12FixedShader>(shader.hash, std::move(record.bytecode),
					shader.dxil ? DX12ShaderFixSource::DxilRegex : DX12ShaderFixSource::DxbcRegex);
			}
			shader.result.groups = std::move(record.groups);
			DX12_LOG("DX12ShaderRegex", "stage=%s,hash=%016llx,disk_hit=%s", shader.stage, shader.hash,
				shader.result.patch ? "patch" : (shader.result.groups.empty() ? "miss" : "match"));
			return;
		}
	}
	if (needsAssembly && original.empty())
		original = DX12CopyOriginalShaderBytecode(shader.stage, shader.hash);
	if (!needsAssembly && shader.cache && shader.cache->ExportsFixed())
		shader.cache->ExportCandidate(shader.hash, shader.stage, generation, {}, {}, shader.dxil);
	const bool complete = !needsAssembly || MatchInstructions(shader, original, generation);
	std::sort(shader.result.groups.begin(), shader.result.groups.end());
	if (complete && cacheKey) {
		const auto bytes = shader.result.patch ? std::span<const unsigned char>(shader.result.patch->bytes) :
			std::span<const unsigned char>{};
		const auto gameGroups = shader.result.gameGroups ? std::span<const uint32_t>(*shader.result.gameGroups) :
			std::span<const uint32_t>{};
		shader.cache->Store(shader.hash, shader.stage, *cacheKey, shader.result.groups, gameGroups, bytes, generation);
	}
}
}

bool DX12ResetShaderRegexMatchesLocked(std::shared_ptr<const DX12ShaderRegexCache> cache)
{
	diskCache = std::move(cache);
	shaderMatches.clear();
	unlinkedRegexShaders.clear();
	hasPatterns = std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return bool(entry.second.pattern); });
	// With export enabled, even a cold model-only or nonmatching group may
	// need to remove a stale candidate. An empty config leaves the directory alone.
	needsFixMatch = (diskCache && diskCache->ExportsFixed() && !gShaderRegexes.empty()) ||
		std::any_of(gShaderRegexes.begin(), gShaderRegexes.end(),
		[](const auto &entry) { return entry.second.edits && entry.second.edits->ChangesBytecode(); });
	return needsFixMatch;
}

std::shared_ptr<const DX12FixedShader> DX12ShaderRegexPatchLocked(UINT64 hash)
{
	const auto found = shaderMatches.find(hash);
	return found == shaderMatches.end() ? nullptr : found->second.patch;
}

bool DX12ShaderRegexMatchedLocked(const Bunny::ShaderRegexConfig &group, uint64_t hash, const std::string &model, bool boundDxilPatch)
{
	if (unlinkedRegexShaders.contains(hash))
		return false;
	const auto found = shaderMatches.find(hash);
	if (found != shaderMatches.end()) {
		const auto &groups = !boundDxilPatch && found->second.gameGroups ? *found->second.gameGroups : found->second.groups;
		return std::binary_search(groups.begin(), groups.end(), group.groupIndex);
	}
	return !group.pattern && !group.excludedHashes.contains(hash) && ShaderModelMatchesRegex(group, model);
}

// Returns holding gModLock exclusively, with the shader matches ready for the
// same configuration that the caller will use to build its PSO plan.
void DX12AcquireShaderOverrideMatchLock(ID3D12PipelineState *pipelineState, bool needFilterValues)
{
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	while (needsFixMatch || ((hasPatterns || (diskCache && !gShaderRegexes.empty())) &&
		(needFilterValues || DX12ModHasActiveShaderOverrides()))) {
		DX12PsoShaderInfo info;
		if (!DX12GetPipelineStateShaderInfo(pipelineState, &info))
			return;
		std::vector<ShaderMatchWork> work;
		if (info.hasCS)
			CollectShaderLocked("cs", info.cs, info.csModel, work);
		else
			info.VisitGraphics([&](const char *stage, UINT64 hash, const std::string &model) {
				CollectShaderLocked(stage, hash, model, work);
			});
		if (work.empty())
			return;
		const auto generation = gShaderFixGeneration;
		ReleaseSRWLockExclusive(&gModLock);
		for (auto &shader : work)
			ResolveShader(shader, generation);
		DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
		if (generation == gShaderFixGeneration) {
			for (auto &shader : work)
				shaderMatches.try_emplace(shader.hash, std::move(shader.result));
		}
	}
}

// Return with the shared snapshot lock held. Only a cold PSO with replacement
// rules needs exclusive access to populate the per-shader cache after F10.
void DX12AcquireShaderFixSnapshotLock(ID3D12PipelineState *pipelineState)
{
	UINT64 prepared = 0;
	for (;;) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		if (!needsFixMatch || prepared == gShaderFixGeneration)
			return;
		const auto found = gPsoRecords.find(pipelineState);
		if (found == gPsoRecords.end() || found->second.replacement ||
			found->second.replacementNoopGeneration == gShaderFixGeneration)
			return;
		ReleaseSRWLockShared(&gModLock);
		DX12AcquireShaderOverrideMatchLock(pipelineState);
		prepared = gShaderFixGeneration;
		ReleaseSRWLockExclusive(&gModLock);
	}
}

bool DX12ModFindShaderRegexPatchBytes(UINT64 hash, std::vector<uint8_t> &outBytes)
{
	outBytes.clear();
	if (!hash)
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && it->second.patch && !it->second.patch->bytes.empty()) {
		outBytes.assign(it->second.patch->bytes.begin(), it->second.patch->bytes.end());
	}
	ReleaseSRWLockShared(&gModLock);
	return !outBytes.empty();
}

bool DX12ModLookupShaderRegexInfoText(UINT64 hash, std::wstring *outInfoText)
{
	if (outInfoText)
		outInfoText->clear();
	if (!hash || !outInfoText)
		return false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	if (unlinkedRegexShaders.contains(hash)) {
		ReleaseSRWLockShared(&gModLock);
		return false;
	}
	std::vector<std::wstring> matchedNames;
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && !it->second.groups.empty()) {
		for (const auto &[name, group] : gShaderRegexes) {
			if (std::binary_search(it->second.groups.begin(), it->second.groups.end(), group.groupIndex))
				matchedNames.push_back(group.section);
		}
	}
	ReleaseSRWLockShared(&gModLock);
	if (matchedNames.empty())
		return false;
	std::sort(matchedNames.begin(), matchedNames.end());
	std::wstring text = L"ShaderRegex: ";
	for (size_t i = 0; i < matchedNames.size(); ++i) {
		if (i)
			text += L", ";
		text += matchedNames[i];
	}
	*outInfoText = std::move(text);
	return true;
}

bool DX12ModUnlinkShaderRegexForHash(UINT64 hash)
{
	if (!hash)
		return false;
	bool unlinked = false;
	DX12_LOCK_ACQUIRE_EXCLUSIVE(&gModLock, "Lock.modExclusive");
	const auto it = shaderMatches.find(hash);
	if (it != shaderMatches.end() && (!it->second.groups.empty() || it->second.patch)) {
		shaderMatches.erase(it);
		unlinked = true;
	}
	if (unlinked) {
		unlinkedRegexShaders.insert(hash);
		++gShaderFixGeneration;
		InterlockedIncrement64(
			reinterpret_cast<volatile LONG64 *>(&gShaderOverrideNegativeCacheGeneration));
		for (auto &item : gPsoRecords) {
			gShaderFixIndex.PrepareReload(item.second.previousReplacement, item.second.replacement, true);
			item.second.replacementNoopGeneration = 0;
		}
	}
	ReleaseSRWLockExclusive(&gModLock);
	if (unlinked) {
		DX12HuntClearShaderInfoCache();
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12_LOG("DX12ShaderRegexUnlink", "hash=%016llx", static_cast<unsigned long long>(hash));
	}
	return unlinked;
}

bool DX12PlanDxilIniParamsRangeId(std::string_view listing, const std::vector<std::string> &declarations,
	int configuredIniParamsRegister, uint32_t &outPrimaryId)
{
	uint32_t primaryId = 0;
	bool hasPrimary = false;
	std::map<uint32_t, uint32_t> byReg;
	PlanDxilResourceRangeIds(listing, declarations, configuredIniParamsRegister, primaryId, hasPrimary, byReg);
	outPrimaryId = primaryId;
	return hasPrimary;
}

bool DX12PlanDxilIniParamsRootCbvRangeId(std::string_view listing, uint32_t &outCbvRangeId)
{
	std::vector<DxilCbvMetadataEntry> existingCbvs;
	ScanDxilCbvEntries(listing, existingCbvs);
	uint32_t nextRangeId = 0;
	for (const auto &e : existingCbvs) {
		if (e.space == kPbIniParamsRootCbvSpace && e.lowerBound <= kPbIniParamsRootCbvReg &&
			(e.rangeSize == 0u || kPbIniParamsRootCbvReg - e.lowerBound < e.rangeSize)) {
			// Refuse to hijack or collide with an existing CBV covering b0, space120.
			return false;
		}
		if (e.rangeId >= nextRangeId)
			nextRangeId = e.rangeId + 1u;
	}
	outCbvRangeId = nextRangeId;
	return true;
}

bool DX12InsertDxilIniParamsRootCbv(std::string &listing, int dxilMinor)
{
	std::unordered_set<std::string> definedTypes;
	std::unordered_set<std::string> declaredFuncs;
	std::string_view scan = listing;
	size_t typeInsertion = 0;
	bool inPreamble = true;
	while (!scan.empty()) {
		const auto line = NextDxilCodeLine(scan);
		if (Bunny::ShaderRegexEdits::IsDxilNamedType(line)) {
			const auto eq = line.find('=');
			if (eq != line.npos) {
				auto typeName = line.substr(0, eq);
				while (!typeName.empty() && (typeName.back() == ' ' || typeName.back() == '\t'))
					typeName.remove_suffix(1);
				definedTypes.emplace(typeName);
			}
		} else if (line.starts_with("declare ") || line.starts_with("declare\t")) {
			const auto at = line.find('@');
			const auto lp = at == line.npos ? line.npos : line.find('(', at);
			if (at != line.npos && lp != line.npos)
				declaredFuncs.emplace(line.substr(at, lp - at));
		}
		if (inPreamble) {
			inPreamble = line.starts_with("target ") || line.starts_with("source_filename ") ||
				Bunny::ShaderRegexEdits::IsDxilNamedType(line);
			if (inPreamble)
				typeInsertion = listing.size() - scan.size();
		}
	}

	std::string addedTypes;
	const auto ensureType = [&](std::string_view name, std::string_view fullDecl) {
		if (definedTypes.insert(std::string(name)).second)
			addedTypes.append(fullDecl).push_back('\n');
	};
	ensureType("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
	if (dxilMinor >= 6) {
		ensureType("%dx.types.ResBind", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
		ensureType("%dx.types.ResourceProperties", "%dx.types.ResourceProperties = type { i32, i32 }");
	}
	ensureType("%dx.types.CBufRet.f32", "%dx.types.CBufRet.f32 = type { float, float, float, float }");
	ensureType("%PbIniParamsCbv",
		"%PbIniParamsCbv = type { [" + std::to_string(kPbIniParamsRootCbvFloat4Count) + " x <4 x float>] }");

	std::string addedFuncs;
	const auto ensureFunc = [&](std::string_view symbol, std::string_view fullDecl) {
		if (declaredFuncs.insert(std::string(symbol)).second)
			addedFuncs.append(fullDecl).push_back('\n');
	};
	if (dxilMinor >= 6) {
		ensureFunc("@dx.op.createHandleFromBinding",
			"declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind readnone");
		ensureFunc("@dx.op.annotateHandle",
			"declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
	} else {
		ensureFunc("@dx.op.createHandle",
			"declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) nounwind readonly");
	}
	ensureFunc("@dx.op.cbufferLoadLegacy.f32",
		"declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) nounwind readonly");

	if (!addedTypes.empty())
		listing.insert(typeInsertion, addedTypes);

	std::unordered_map<std::string_view, std::string_view> nodes;
	uint32_t nextMetaId = 0;
	ScanDxilMetadataNodes(listing, nodes, nextMetaId);
	std::vector<DxilCbvMetadataEntry> existingCbvs;
	ScanDxilCbvEntries(listing, existingCbvs);

	const bool hasCollision = std::ranges::any_of(existingCbvs, [](const DxilCbvMetadataEntry &e) {
		return e.space == kPbIniParamsRootCbvSpace && e.lowerBound <= kPbIniParamsRootCbvReg &&
			(e.rangeSize == 0u || kPbIniParamsRootCbvReg - e.lowerBound < e.rangeSize);
	});
	if (hasCollision)
		return false;

	std::string appendedMeta;
	{
		uint32_t cbvRangeId = 0;
		for (const auto &e : existingCbvs) {
			if (e.rangeId >= cbvRangeId)
				cbvRangeId = e.rangeId + 1u;
		}
		const uint32_t entryId = nextMetaId++;
		const std::string entryRef = "!" + std::to_string(entryId);
		appendedMeta.append(entryRef).append(" = !{i32 ")
			.append(std::to_string(cbvRangeId))
			.append(", %PbIniParamsCbv* undef, !\"PbIniParamsCbv\", i32 ")
			.append(std::to_string(kPbIniParamsRootCbvSpace)).append(", i32 ")
			.append(std::to_string(kPbIniParamsRootCbvReg)).append(", i32 1, i32 ")
			.append(std::to_string(kPbIniParamsRootCbvSizeBytes)).append(", null}\n");

		const auto rootIt = nodes.find("!dx.resources");
		if (rootIt == nodes.end()) {
			const uint32_t resRootId = nextMetaId++;
			const uint32_t cbvListId = nextMetaId++;
			std::string epRefs;
			if (const auto epIt = nodes.find("!dx.entryPoints"); epIt != nodes.end())
				epRefs = std::string(epIt->second);
			std::string_view epView = epRefs;
			while (!epView.empty()) {
				const auto epNodeId = TakeDxilMetadataOperand(epView);
				size_t ls = 0, le = 0;
				if (!FindMetadataDefLine(listing, epNodeId, ls, le))
					continue;
				std::string line = listing.substr(ls, le - ls);
				const bool hasCr = !line.empty() && line.back() == '\r';
				if (hasCr)
					line.pop_back();
				const auto open = line.find("!{");
				const auto close = line.rfind('}');
				if (open == std::string::npos || close == std::string::npos || close <= open + 2)
					continue;
				std::string_view body(line.data() + open + 2, close - open - 2);
				std::vector<std::string> ops;
				while (!body.empty())
					ops.emplace_back(TakeDxilMetadataOperand(body));
				if (ops.size() >= 4 && ops[3] == "null") {
					ops[3] = "!" + std::to_string(resRootId);
					std::string rebuilt = line.substr(0, open + 2);
					for (size_t k = 0; k < ops.size(); ++k) {
						if (k > 0)
							rebuilt.append(", ");
						rebuilt.append(ops[k]);
					}
					rebuilt.push_back('}');
					if (hasCr)
						rebuilt.push_back('\r');
					listing.replace(ls, le - ls, rebuilt);
				}
			}
			std::string newRootMeta;
			newRootMeta.append("!dx.resources = !{!").append(std::to_string(resRootId)).append("}\n");
			newRootMeta.append("!").append(std::to_string(resRootId))
				.append(" = !{null, null, !").append(std::to_string(cbvListId)).append(", null}\n");
			newRootMeta.append("!").append(std::to_string(cbvListId))
				.append(" = !{").append(entryRef).append("}\n");
			appendedMeta.insert(0, newRootMeta);
		} else {
			std::string rootRefStr(rootIt->second);
			std::string_view rootRefView = rootRefStr;
			const std::string resTupleId(TakeDxilMetadataOperand(rootRefView));
			std::vector<std::string> resOpsVec;
			if (const auto resTupleIt = nodes.find(resTupleId); resTupleIt != nodes.end()) {
				std::string_view resOps = resTupleIt->second;
				while (!resOps.empty())
					resOpsVec.emplace_back(TakeDxilMetadataOperand(resOps));
			}
			if (resOpsVec.size() >= 4 && resOpsVec[2] == "null") {
				const uint32_t cbvListId = nextMetaId++;
				resOpsVec[2] = "!" + std::to_string(cbvListId);
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, resTupleId, ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const bool hasCr = !line.empty() && line.back() == '\r';
					if (hasCr)
						line.pop_back();
					const auto open = line.find("!{");
					if (open != std::string::npos) {
						std::string rebuilt = line.substr(0, open + 2);
						for (size_t k = 0; k < resOpsVec.size(); ++k) {
							if (k > 0)
								rebuilt.append(", ");
							rebuilt.append(resOpsVec[k]);
						}
						rebuilt.push_back('}');
						if (hasCr)
							rebuilt.push_back('\r');
						listing.replace(ls, le - ls, rebuilt);
					}
				}
				std::string newListLine = "!" + std::to_string(cbvListId) + " = !{" + entryRef + "}\n";
				appendedMeta.insert(0, newListLine);
			} else if (resOpsVec.size() >= 4 && !resOpsVec[2].empty()) {
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, resOpsVec[2], ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const auto open = line.find("!{");
					const auto close = line.rfind('}');
					if (open != std::string::npos && close != std::string::npos && close >= open + 2) {
						std::string_view inside(line.data() + open + 2, close - open - 2);
						const bool emptyInside = inside.find_first_not_of(" \t") == std::string_view::npos;
						line.insert(close, emptyInside ? entryRef : (", " + entryRef));
						listing.replace(ls, le - ls, line);
					}
				}
			}
		}
	}

	if (!addedFuncs.empty() || !appendedMeta.empty()) {
		if (!listing.empty() && listing.back() != '\n')
			listing.push_back('\n');
		listing.append(addedFuncs).append(appendedMeta);
	}
	return !addedTypes.empty() || !addedFuncs.empty() || !appendedMeta.empty();
}

bool DX12PlanDxilAuxSrvRangeIds(std::string_view listing, uint32_t auxSrvCount,
	std::vector<uint32_t> &outSrvRangeIds)
{
	outSrvRangeIds.clear();
	if (auxSrvCount == 0u || auxSrvCount > kPbMaxAuxSrvCount)
		return false;
	std::vector<DxilSrvMetadataEntry> existingSrvs;
	ScanDxilSrvEntries(listing, existingSrvs);
	uint32_t nextRangeId = 0;
	for (const auto &e : existingSrvs) {
		if (e.rangeId >= nextRangeId)
			nextRangeId = e.rangeId + 1u;
	}
	outSrvRangeIds.resize(auxSrvCount);
	for (uint32_t k = 0; k < auxSrvCount; ++k) {
		bool found = false;
		for (const auto &e : existingSrvs) {
			if (e.space == kPbAuxSrvSpace && k >= e.lowerBound &&
				(e.rangeSize == 0u || e.rangeSize == UINT32_MAX || (k - e.lowerBound) < e.rangeSize)) {
				outSrvRangeIds[k] = e.rangeId;
				found = true;
				break;
			}
		}
		if (!found)
			outSrvRangeIds[k] = nextRangeId++;
	}
	return true;
}

bool DX12InsertDxilAuxSrvs(std::string &listing, int dxilMinor, uint32_t auxSrvCount)
{
	if (auxSrvCount == 0u || auxSrvCount > kPbMaxAuxSrvCount)
		return false;

	std::unordered_set<std::string> definedTypes;
	std::unordered_set<std::string> declaredFuncs;
	std::string_view scan = listing;
	size_t typeInsertion = 0;
	bool inPreamble = true;
	while (!scan.empty()) {
		const auto line = NextDxilCodeLine(scan);
		if (Bunny::ShaderRegexEdits::IsDxilNamedType(line)) {
			const auto eq = line.find('=');
			if (eq != line.npos) {
				auto typeName = line.substr(0, eq);
				while (!typeName.empty() && (typeName.back() == ' ' || typeName.back() == '\t'))
					typeName.remove_suffix(1);
				definedTypes.emplace(typeName);
			}
		} else if (line.starts_with("declare ") || line.starts_with("declare\t")) {
			const auto at = line.find('@');
			const auto lp = at == line.npos ? line.npos : line.find('(', at);
			if (at != line.npos && lp != line.npos)
				declaredFuncs.emplace(line.substr(at, lp - at));
		}
		if (inPreamble) {
			inPreamble = line.starts_with("target ") || line.starts_with("source_filename ") ||
				Bunny::ShaderRegexEdits::IsDxilNamedType(line);
			if (inPreamble)
				typeInsertion = listing.size() - scan.size();
		}
	}

	std::string addedTypes;
	const auto ensureType = [&](std::string_view name, std::string_view fullDecl) {
		if (definedTypes.insert(std::string(name)).second)
			addedTypes.append(fullDecl).push_back('\n');
	};
	ensureType("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
	ensureType("%dx.types.ResRet.f32", "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }");
	ensureType("%\"class.Texture2D<vector<float, 4> >\"",
		"%\"class.Texture2D<vector<float, 4> >\" = type { <4 x float>, %\"class.Texture2D<vector<float, 4> >::mips_type\" }");
	ensureType("%\"class.Texture2D<vector<float, 4> >::mips_type\"",
		"%\"class.Texture2D<vector<float, 4> >::mips_type\" = type { i32 }");
	if (dxilMinor >= 6) {
		ensureType("%dx.types.ResBind", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
		ensureType("%dx.types.ResourceProperties", "%dx.types.ResourceProperties = type { i32, i32 }");
	}

	std::string addedFuncs;
	const auto ensureFunc = [&](std::string_view symbol, std::string_view fullDecl) {
		if (declaredFuncs.insert(std::string(symbol)).second)
			addedFuncs.append(fullDecl).push_back('\n');
	};
	if (dxilMinor >= 6) {
		ensureFunc("@dx.op.createHandleFromBinding",
			"declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind readnone");
		ensureFunc("@dx.op.annotateHandle",
			"declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) nounwind readnone");
	} else {
		ensureFunc("@dx.op.createHandle",
			"declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) nounwind readonly");
	}

	if (!addedTypes.empty())
		listing.insert(typeInsertion, addedTypes);

	std::unordered_map<std::string_view, std::string_view> nodes;
	uint32_t nextMetaId = 0;
	ScanDxilMetadataNodes(listing, nodes, nextMetaId);
	std::vector<DxilSrvMetadataEntry> existingSrvs;
	ScanDxilSrvEntries(listing, existingSrvs);

	uint32_t nextRangeId = 0;
	for (const auto &e : existingSrvs) {
		if (e.rangeId >= nextRangeId)
			nextRangeId = e.rangeId + 1u;
	}

	std::vector<std::string> newEntryRefs;
	std::string appendedMeta;
	uint32_t elemTypeMetaId = UINT32_MAX;
	for (uint32_t k = 0; k < auxSrvCount; ++k) {
		const bool already = std::ranges::any_of(existingSrvs, [k](const DxilSrvMetadataEntry &e) {
			return e.space == kPbAuxSrvSpace && k >= e.lowerBound &&
				(e.rangeSize == 0u || e.rangeSize == UINT32_MAX || (k - e.lowerBound) < e.rangeSize);
		});
		if (already)
			continue;
		if (elemTypeMetaId == UINT32_MAX) {
			elemTypeMetaId = nextMetaId++;
			appendedMeta.append("!").append(std::to_string(elemTypeMetaId))
				.append(" = !{i32 0, i32 9}\n");
		}
		const uint32_t rangeId = nextRangeId++;
		const uint32_t entryId = nextMetaId++;
		const std::string entryRef = "!" + std::to_string(entryId);
		appendedMeta.append(entryRef).append(" = !{i32 ")
			.append(std::to_string(rangeId))
			.append(", %\"class.Texture2D<vector<float, 4> >\"* undef, !\"PbAuxSrv")
			.append(std::to_string(k)).append("\", i32 ")
			.append(std::to_string(kPbAuxSrvSpace)).append(", i32 ")
			.append(std::to_string(k)).append(", i32 1, i32 2, i32 0, !")
			.append(std::to_string(elemTypeMetaId)).append("}\n");
		newEntryRefs.push_back(entryRef);
	}

	if (!newEntryRefs.empty()) {
		std::string joinedRefs;
		for (size_t i = 0; i < newEntryRefs.size(); ++i) {
			if (i > 0)
				joinedRefs.append(", ");
			joinedRefs.append(newEntryRefs[i]);
		}

		const auto rootIt = nodes.find("!dx.resources");
		if (rootIt == nodes.end()) {
			const uint32_t resRootId = nextMetaId++;
			const uint32_t srvListId = nextMetaId++;
			std::string epRefs;
			if (const auto epIt = nodes.find("!dx.entryPoints"); epIt != nodes.end())
				epRefs = std::string(epIt->second);
			std::string_view epView = epRefs;
			while (!epView.empty()) {
				const auto epNodeId = TakeDxilMetadataOperand(epView);
				size_t ls = 0, le = 0;
				if (!FindMetadataDefLine(listing, epNodeId, ls, le))
					continue;
				std::string line = listing.substr(ls, le - ls);
				const bool hasCr = !line.empty() && line.back() == '\r';
				if (hasCr)
					line.pop_back();
				const auto open = line.find("!{");
				const auto close = line.rfind('}');
				if (open == std::string::npos || close == std::string::npos || close <= open + 2)
					continue;
				std::string_view body(line.data() + open + 2, close - open - 2);
				std::vector<std::string> ops;
				while (!body.empty())
					ops.emplace_back(TakeDxilMetadataOperand(body));
				if (ops.size() >= 4 && ops[3] == "null") {
					ops[3] = "!" + std::to_string(resRootId);
					std::string rebuilt = line.substr(0, open + 2);
					for (size_t k = 0; k < ops.size(); ++k) {
						if (k > 0)
							rebuilt.append(", ");
						rebuilt.append(ops[k]);
					}
					rebuilt.push_back('}');
					if (hasCr)
						rebuilt.push_back('\r');
					listing.replace(ls, le - ls, rebuilt);
				}
			}
			std::string newRootMeta;
			newRootMeta.append("!dx.resources = !{!").append(std::to_string(resRootId)).append("}\n");
			newRootMeta.append("!").append(std::to_string(resRootId))
				.append(" = !{!").append(std::to_string(srvListId)).append(", null, null, null}\n");
			newRootMeta.append("!").append(std::to_string(srvListId))
				.append(" = !{").append(joinedRefs).append("}\n");
			appendedMeta.insert(0, newRootMeta);
		} else {
			std::string rootRefStr(rootIt->second);
			std::string_view rootRefView = rootRefStr;
			const std::string resTupleId(TakeDxilMetadataOperand(rootRefView));
			std::vector<std::string> resOpsVec;
			if (const auto resTupleIt = nodes.find(resTupleId); resTupleIt != nodes.end()) {
				std::string_view resOps = resTupleIt->second;
				while (!resOps.empty())
					resOpsVec.emplace_back(TakeDxilMetadataOperand(resOps));
			}
			if (resOpsVec.size() >= 4 && resOpsVec[0] == "null") {
				const uint32_t srvListId = nextMetaId++;
				resOpsVec[0] = "!" + std::to_string(srvListId);
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, resTupleId, ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const bool hasCr = !line.empty() && line.back() == '\r';
					if (hasCr)
						line.pop_back();
					const auto open = line.find("!{");
					if (open != std::string::npos) {
						std::string rebuilt = line.substr(0, open + 2);
						for (size_t k = 0; k < resOpsVec.size(); ++k) {
							if (k > 0)
								rebuilt.append(", ");
							rebuilt.append(resOpsVec[k]);
						}
						rebuilt.push_back('}');
						if (hasCr)
							rebuilt.push_back('\r');
						listing.replace(ls, le - ls, rebuilt);
					}
				}
				std::string newListLine = "!" + std::to_string(srvListId) + " = !{" + joinedRefs + "}\n";
				appendedMeta.insert(0, newListLine);
			} else if (resOpsVec.size() >= 4 && !resOpsVec[0].empty()) {
				size_t ls = 0, le = 0;
				if (FindMetadataDefLine(listing, resOpsVec[0], ls, le)) {
					std::string line = listing.substr(ls, le - ls);
					const auto open = line.find("!{");
					const auto close = line.rfind('}');
					if (open != std::string::npos && close != std::string::npos && close >= open + 2) {
						std::string_view inside(line.data() + open + 2, close - open - 2);
						const bool emptyInside = inside.find_first_not_of(" \t") == std::string_view::npos;
						line.insert(close, emptyInside ? joinedRefs : (", " + joinedRefs));
						listing.replace(ls, le - ls, line);
					}
				}
			}
		}
	}

	if (!addedFuncs.empty() || !appendedMeta.empty()) {
		if (!listing.empty() && listing.back() != '\n')
			listing.push_back('\n');
		listing.append(addedFuncs).append(appendedMeta);
	}
	return !addedTypes.empty() || !addedFuncs.empty() || !appendedMeta.empty();
}

bool DX12InsertDxilDeclarations(std::string &listing, const std::vector<std::string> &declarations,
	int dxilMinor, bool &insertedResources)
{
	return InsertDxilDeclarations(listing, declarations, dxilMinor, insertedResources);
}

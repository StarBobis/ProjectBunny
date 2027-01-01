#include "DX12DxilDisassembly.h"
#include "DX12DxilPsEpilogue.h"
#include "DX12ShaderModelParse.h"
#include <algorithm>
#include <cstring>
#include <d3d12shader.h>
#include <map>
#include <unordered_map>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Parts = std::map<UINT32, ComPtr<IDxcBlob>>;

constexpr UINT32 kPartPsv0 = DXC_FOURCC('P', 'S', 'V', '0');
constexpr UINT32 kPartDebugName = DXC_FOURCC('I', 'L', 'D', 'N');
constexpr UINT32 kPartDebugInfo = DXC_FOURCC('I', 'L', 'D', 'B');
constexpr uint32_t kPsvResTypeCbv = 2u;
constexpr uint32_t kPsvResTypeSrvTyped = 3u;
constexpr uint32_t kPsvResKindTexture1D = 1u;
constexpr uint32_t kPsvResKindTexture2D = 2u;
constexpr uint32_t kPsvResKindTypedBuffer = 10u;
constexpr uint32_t kPsvResKindCBuffer = 13u;

struct DxilResourceStrideKey {
	unsigned list = 0;
	std::string space;
	std::string lowerBound;
	std::string rangeSize;

	auto operator<=>(const DxilResourceStrideKey &) const = default;
};

struct Psv0View {
	const uint8_t *runtimeInfo = nullptr;
	uint32_t runtimeInfoSize = 0;
	uint32_t resourceCount = 0;
	uint32_t bindInfoSize = 0;
	const uint8_t *bindInfos = nullptr;
	const uint8_t *tail = nullptr;
	size_t tailSize = 0;
};

ComPtr<IDxcBlob> Finish(HRESULT hr, const ComPtr<IDxcOperationResult> &op, const char *stage, std::string &diagnostics)
{
	HRESULT status = E_FAIL;
	ComPtr<IDxcBlob> result;
	if (SUCCEEDED(hr) && op && SUCCEEDED(op->GetStatus(&status)) && SUCCEEDED(status) &&
		SUCCEEDED(op->GetResult(&result)) && result && result->GetBufferSize())
		return result;
	diagnostics = stage;
	ComPtr<IDxcBlobEncoding> error;
	if (op && SUCCEEDED(op->GetErrorBuffer(&error)) && error && error->GetBufferSize()) {
		diagnostics += ": ";
		diagnostics.append(static_cast<const char *>(error->GetBufferPointer()), error->GetBufferSize());
	}
	return {};
}

bool ReadParts(IDxcContainerReflection *reflection, IDxcBlob *container, Parts &parts)
{
	UINT32 count = 0;
	if (FAILED(reflection->Load(container)) || FAILED(reflection->GetPartCount(&count)))
		return false;
	for (UINT32 i = 0; i < count; ++i) {
		UINT32 kind;
		ComPtr<IDxcBlob> part;
		if (FAILED(reflection->GetPartKind(i, &kind)) || FAILED(reflection->GetPartContent(i, &part)) ||
			!part || !parts.emplace(kind, std::move(part)).second)
			return false;
	}
	return parts.contains(DXC_PART_DXIL);
}

bool RegeneratedPart(UINT32 kind)
{
	return kind == DXC_PART_DXIL || kind == DXC_PART_REFLECTION_DATA || kind == DXC_PART_SHADER_HASH ||
		kind == kPartDebugName || kind == kPartDebugInfo;
}

std::string_view MetadataBlock(std::string_view listing)
{
	const auto start = listing.find("\n!");
	return start == listing.npos ? std::string_view{} : listing.substr(start + 1);
}

// Parse top-level comma-separated operands in an LLVM metadata tuple body,
// respecting double-quoted strings and nested braces/angle brackets.
std::string_view TakeMetadataOperand(std::string_view &args)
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

// DXC can report the element type's size while the driver uses the stride
// recorded in !dx.resources. Key structured buffer strides by (list, space,
// lowerBound, rangeSize) so adding a non-structured IniParams SRV does not
// shift unrelated structured UAV/SRV entries while any stride mismatch fails.
bool ResourceStrides(const Parts &parts, std::string_view text, std::map<DxilResourceStrideKey, std::string> &strides)
{
	ComPtr<IDxcBlobUtf8> listing;
	if (text.empty()) {
		const auto &program = parts.at(DXC_PART_DXIL);
		listing = DX12DisassembleDxil({static_cast<const uint8_t *>(program->GetBufferPointer()), program->GetBufferSize()});
		if (!listing)
			return false;
		text = MetadataBlock({listing->GetStringPointer(), listing->GetStringLength()});
	}
	if (text.empty())
		return false;
	std::unordered_map<std::string_view, std::string_view> nodes;
	while (!text.empty()) {
		const auto end = text.find_first_of("\r\n");
		const auto line = text.substr(0, end);
		text.remove_prefix(end == text.npos ? text.size() : end + 1);
		if (line.starts_with('!') && line.ends_with('}')) {
			const auto split = line.find(" = !{");
			if (split != line.npos)
				nodes.emplace(line.substr(0, split), line.substr(split + 5, line.size() - split - 6));
		}
	}
	nodes.emplace("null", "");
	const auto root = nodes.find("!dx.resources");
	if (root == nodes.end() || !nodes.contains(root->second))
		return false;
	auto resources = nodes.at(root->second);
	// The first two resource lists are SRVs and UAVs. Their final operand
	// is either null or the extended view properties, including stride.
	for (unsigned list = 0; list < 2; ++list) {
		const auto group = TakeMetadataOperand(resources);
		if (!nodes.contains(group))
			return false;
		auto entries = nodes.at(group);
		while (!entries.empty()) {
			const auto entry = nodes.find(TakeMetadataOperand(entries));
			if (entry == nodes.end())
				return false;
			auto record = entry->second;
			const auto rangeId = TakeMetadataOperand(record);
			const auto typeUndef = TakeMetadataOperand(record);
			const auto name = TakeMetadataOperand(record);
			const auto space = TakeMetadataOperand(record);
			const auto lowerBound = TakeMetadataOperand(record);
			const auto rangeSize = TakeMetadataOperand(record);
			const auto resKind = TakeMetadataOperand(record);
			if (rangeId.empty() || typeUndef.empty() || name.empty() ||
				space.empty() || lowerBound.empty() || rangeSize.empty() || resKind.empty())
				return false;
			std::string_view lastOperand;
			while (!record.empty())
				lastOperand = TakeMetadataOperand(record);
			const auto properties = nodes.find(lastOperand);
			if (properties == nodes.end())
				return false;
			auto fields = properties->second;
			std::string_view stride;
			while (!fields.empty()) {
				const auto tag = TakeMetadataOperand(fields);
				if (fields.empty())
					return false;
				const auto value = TakeMetadataOperand(fields);
				if (tag == "i32 1") { // DXIL structured buffer stride
					if (!stride.empty() && stride != value)
						return false;
					stride = value;
				}
			}
			if (!stride.empty() || resKind == "i32 12") {
				DxilResourceStrideKey key{
					list, std::string(space), std::string(lowerBound), std::string(rangeSize)
				};
				if (!strides.emplace(std::move(key), std::string(stride)).second)
					return false;
			}
		}
	}
	return !strides.empty();
}

bool SameBindDesc(const D3D12_SHADER_INPUT_BIND_DESC &a, const D3D12_SHADER_INPUT_BIND_DESC &b)
{
	// NumSamples carries the structure stride for structured SRVs and UAVs.
	return a.Type == b.Type && a.Space == b.Space && a.BindPoint == b.BindPoint &&
		a.BindCount == b.BindCount && a.Dimension == b.Dimension &&
		a.ReturnType == b.ReturnType && a.NumSamples == b.NumSamples;
}

bool IsSrvType(D3D_SHADER_INPUT_TYPE type)
{
	return type == D3D_SIT_TEXTURE || type == D3D_SIT_TBUFFER ||
		type == D3D_SIT_STRUCTURED || type == D3D_SIT_BYTEADDRESS;
}

bool IsAllowedAddedAuxSrvBinding(const D3D12_SHADER_INPUT_BIND_DESC &bind)
{
	return bind.Type == D3D_SIT_TEXTURE &&
		bind.Space == kPbAuxSrvSpace &&
		bind.BindPoint < kPbMaxAuxSrvCount &&
		bind.BindCount == 1u &&
		bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2D &&
		bind.ReturnType == D3D_RETURN_TYPE_FLOAT;
}

bool IsAllowedAddedIniParamsBinding(const D3D12_SHADER_INPUT_BIND_DESC &bind, int configuredIniParamsRegister)
{
	if (configuredIniParamsRegister >= 0 &&
		bind.Type == D3D_SIT_CBUFFER && bind.Space == 120u &&
		bind.BindPoint == 0u && bind.BindCount == 1u) {
		return true;
	}
	if (IsAllowedAddedAuxSrvBinding(bind))
		return true;
	if (bind.Space != 0 || bind.Type != D3D_SIT_TEXTURE ||
		bind.ReturnType != D3D_RETURN_TYPE_FLOAT || bind.BindCount != 1)
		return false;
	const bool isTex1D = bind.Dimension == D3D_SRV_DIMENSION_TEXTURE1D;
	const bool isBuf = bind.Dimension == D3D_SRV_DIMENSION_BUFFER;
	if (!isTex1D && !isBuf)
		return false;
	const bool nameMatch = bind.Name && !_stricmp(bind.Name, "IniParams");
	const bool regMatch = configuredIniParamsRegister >= 0 &&
		bind.BindPoint == static_cast<UINT>(configuredIniParamsRegister);
	return nameMatch || regMatch;
}

// PSV can be identical for structured buffers with different element strides.
// Reflect the executable program itself, including when the optional STAT part was stripped.
// Allow adding at most one IniParams SRV binding (Texture1D<float4> or Buffer<float4> in space 0)
// that does not overlap any original SRV range, while preserving every original binding and stride.
bool CompareResourceBindings(IDxcUtils *utils, const Parts &original, const Parts &edited,
	int configuredIniParamsRegister, std::vector<D3D12_SHADER_INPUT_BIND_DESC> &addedBindings,
	std::string_view originalListing = {}, std::string_view editedListing = {})
{
	addedBindings.clear();
	const auto reflect = [utils](const Parts &parts, ComPtr<ID3D12ShaderReflection> &reflection, D3D12_SHADER_DESC &desc) {
		const auto &program = parts.at(DXC_PART_DXIL);
		const DxcBuffer data{program->GetBufferPointer(), program->GetBufferSize(), DXC_CP_ACP};
		return SUCCEEDED(utils->CreateReflection(&data, IID_PPV_ARGS(&reflection))) && reflection &&
			SUCCEEDED(reflection->GetDesc(&desc));
	};
	ComPtr<ID3D12ShaderReflection> game, patch;
	D3D12_SHADER_DESC before{}, after{};
	if (!reflect(original, game, before) || !reflect(edited, patch, after) ||
		after.BoundResources < before.BoundResources ||
		after.BoundResources > before.BoundResources + static_cast<UINT>(kPbMaxAuxSrvCount + 1u))
		return false;

	std::vector<D3D12_SHADER_INPUT_BIND_DESC> gameBinds(before.BoundResources);
	std::vector<D3D12_SHADER_INPUT_BIND_DESC> patchBinds(after.BoundResources);
	bool structured = false;
	for (UINT i = 0; i < before.BoundResources; ++i) {
		if (FAILED(game->GetResourceBindingDesc(i, &gameBinds[i])))
			return false;
		const auto type = gameBinds[i].Type;
		structured |= type == D3D_SIT_STRUCTURED || type == D3D_SIT_UAV_RWSTRUCTURED ||
			type == D3D_SIT_UAV_APPEND_STRUCTURED || type == D3D_SIT_UAV_CONSUME_STRUCTURED ||
			type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
	}
	for (UINT i = 0; i < after.BoundResources; ++i) {
		if (FAILED(patch->GetResourceBindingDesc(i, &patchBinds[i])))
			return false;
	}

	std::vector<bool> matchedPatch(patchBinds.size(), false);
	for (const auto &gb : gameBinds) {
		bool found = false;
		for (size_t j = 0; j < patchBinds.size(); ++j) {
			if (!matchedPatch[j] && SameBindDesc(gb, patchBinds[j])) {
				matchedPatch[j] = true;
				found = true;
				break;
			}
		}
		if (!found)
			return false;
	}

	for (size_t j = 0; j < patchBinds.size(); ++j) {
		if (matchedPatch[j])
			continue;
		const auto &added = patchBinds[j];
		if (!IsAllowedAddedIniParamsBinding(added, configuredIniParamsRegister))
			return false;
		for (const auto &gb : gameBinds) {
			const bool sameClass = (added.Type == D3D_SIT_CBUFFER) ?
				(gb.Type == D3D_SIT_CBUFFER) : IsSrvType(gb.Type);
			if (gb.Space == added.Space && sameClass) {
				const bool overlaps = added.BindPoint >= gb.BindPoint &&
					(gb.BindCount == 0 || added.BindPoint - gb.BindPoint < gb.BindCount);
				if (overlaps)
					return false;
			}
		}
		addedBindings.push_back(added);
	}
	size_t addedIniCount = 0;
	size_t addedAuxCount = 0;
	for (const auto &ab : addedBindings) {
		if (IsAllowedAddedAuxSrvBinding(ab))
			++addedAuxCount;
		else
			++addedIniCount;
	}
	if (addedIniCount > 1 || addedAuxCount > kPbMaxAuxSrvCount)
		return false;

	if (!structured)
		return true;
	// Matching already has the canonical game listing. Instruction-only
	// replacements retain its entire metadata block byte for byte.
	const auto metadata = MetadataBlock(originalListing);
	if (addedBindings.empty() && !metadata.empty() && metadata == MetadataBlock(editedListing))
		return true;
	std::map<DxilResourceStrideKey, std::string> gameStrides, patchStrides;
	return ResourceStrides(original, metadata, gameStrides) && ResourceStrides(edited, {}, patchStrides) &&
		gameStrides == patchStrides;
}

bool ParsePsv0View(IDxcBlob *blob, Psv0View &out)
{
	out = {};
	if (!blob)
		return false;
	const auto *data = static_cast<const uint8_t *>(blob->GetBufferPointer());
	const size_t size = blob->GetBufferSize();
	if (!data || size < 8)
		return false;
	uint32_t runtimeInfoSize = 0;
	if (!dx12_shader_parse::ReadU32LE(data, size, 0, &runtimeInfoSize) || runtimeInfoSize > size - 4)
		return false;
	const size_t resHeaderOffset = static_cast<size_t>(4) + runtimeInfoSize;
	uint32_t resourceCount = 0;
	if (!dx12_shader_parse::ReadU32LE(data, size, resHeaderOffset, &resourceCount))
		return false;
	size_t pos = resHeaderOffset + 4;
	uint32_t bindInfoSize = 0;
	const uint8_t *bindInfos = nullptr;
	if (resourceCount > 0) {
		if (!dx12_shader_parse::ReadU32LE(data, size, pos, &bindInfoSize) || bindInfoSize < 16)
			return false;
		pos += 4;
		if (pos > size || resourceCount > (size - pos) / bindInfoSize)
			return false;
		bindInfos = data + pos;
		pos += static_cast<size_t>(resourceCount) * bindInfoSize;
	}
	out.runtimeInfo = data + 4;
	out.runtimeInfoSize = runtimeInfoSize;
	out.resourceCount = resourceCount;
	out.bindInfoSize = bindInfoSize;
	out.bindInfos = bindInfos;
	out.tail = data + pos;
	out.tailSize = size - pos;
	return true;
}

bool CheckPsv0Compatible(IDxcBlob *before, IDxcBlob *after,
	const std::vector<D3D12_SHADER_INPUT_BIND_DESC> &addedBindings)
{
	if (!before || !after)
		return false;
	if (addedBindings.empty()) {
		return before->GetBufferSize() == after->GetBufferSize() &&
			(!before->GetBufferSize() ||
			 !std::memcmp(before->GetBufferPointer(), after->GetBufferPointer(), before->GetBufferSize()));
	}
	Psv0View bv{}, av{};
	if (!ParsePsv0View(before, bv) || !ParsePsv0View(after, av))
		return false;
	if (bv.runtimeInfoSize != av.runtimeInfoSize ||
		(bv.runtimeInfoSize && std::memcmp(bv.runtimeInfo, av.runtimeInfo, bv.runtimeInfoSize) != 0))
		return false;
	if (bv.tailSize != av.tailSize ||
		(bv.tailSize && std::memcmp(bv.tail, av.tail, bv.tailSize) != 0))
		return false;
	if (av.resourceCount != bv.resourceCount + addedBindings.size() || av.bindInfoSize < 16)
		return false;
	if (bv.resourceCount > 0 && bv.bindInfoSize < 16)
		return false;

	std::vector<bool> matchedAfter(av.resourceCount, false);
	const size_t cmpBytes = bv.resourceCount > 0 ?
		(std::min)(static_cast<size_t>(bv.bindInfoSize), static_cast<size_t>(av.bindInfoSize)) : 0;
	for (uint32_t i = 0; i < bv.resourceCount; ++i) {
		const uint8_t *bEntry = bv.bindInfos + static_cast<size_t>(i) * bv.bindInfoSize;
		bool found = false;
		for (uint32_t j = 0; j < av.resourceCount; ++j) {
			if (matchedAfter[j])
				continue;
			const uint8_t *aEntry = av.bindInfos + static_cast<size_t>(j) * av.bindInfoSize;
			if (!std::memcmp(bEntry, aEntry, cmpBytes)) {
				matchedAfter[j] = true;
				found = true;
				break;
			}
		}
		if (!found)
			return false;
	}

	std::vector<bool> matchedAdded(addedBindings.size(), false);
	for (uint32_t j = 0; j < av.resourceCount; ++j) {
		if (matchedAfter[j])
			continue;
		const uint8_t *aEntry = av.bindInfos + static_cast<size_t>(j) * av.bindInfoSize;
		uint32_t resType = 0, space = 0, lower = 0, upper = 0, resKind = 0, resFlags = 0;
		if (!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 0, &resType) ||
			!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 4, &space) ||
			!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 8, &lower) ||
			!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 12, &upper))
			return false;
		if (av.bindInfoSize >= 24) {
			if (!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 16, &resKind) ||
				!dx12_shader_parse::ReadU32LE(aEntry, av.bindInfoSize, 20, &resFlags))
				return false;
		}
		bool found = false;
		for (size_t k = 0; k < addedBindings.size(); ++k) {
			if (matchedAdded[k])
				continue;
			const auto &added = addedBindings[k];
			const bool isCbv = added.Type == D3D_SIT_CBUFFER;
			const uint32_t expectedType = isCbv ? kPsvResTypeCbv : kPsvResTypeSrvTyped;
			const uint32_t expectedKind = isCbv ? kPsvResKindCBuffer :
				(added.Dimension == D3D_SRV_DIMENSION_BUFFER ? kPsvResKindTypedBuffer :
				 added.Dimension == D3D_SRV_DIMENSION_TEXTURE2D ? kPsvResKindTexture2D : kPsvResKindTexture1D);
			if (resType == expectedType && space == added.Space &&
				lower == added.BindPoint && upper == added.BindPoint &&
				(av.bindInfoSize < 24 || (resKind == expectedKind && resFlags == 0))) {
				matchedAdded[k] = true;
				found = true;
				break;
			}
		}
		if (!found)
			return false;
	}
	return std::ranges::all_of(matchedAdded, [](bool m) { return m; });
}

// F9 text omits root signatures and private data. Everything else outside
// the regenerated program, reflection and hash must survive byte-for-byte,
// except when an IniParams SRV binding was added: PSV0 may grow by that exact
// binding (with identical RuntimeInfo and trailing tables), and a stale game
// embedded RTS0 is omitted so the derived augmented root signature binds cleanly.
bool PreserveParts(IDxcContainerBuilder *builder, const Parts &original, const Parts &edited,
	const std::vector<D3D12_SHADER_INPUT_BIND_DESC> &addedBindings)
{
	const bool addedIniParams = !addedBindings.empty();
	for (const auto &[kind, before] : original) {
		if (RegeneratedPart(kind))
			continue;
		const auto after = edited.find(kind);
		if (kind == kPartPsv0) {
			if (after == edited.end() || !CheckPsv0Compatible(before.Get(), after->second.Get(), addedBindings))
				return false;
			continue;
		}
		if (kind == DXC_PART_ROOT_SIGNATURE && addedIniParams) {
			if (after != edited.end())
				return false;
			continue;
		}
		if (after == edited.end()) {
			if (!builder || (kind != DXC_PART_ROOT_SIGNATURE && kind != DXC_PART_PRIVATE_DATA) ||
				FAILED(builder->AddPart(kind, before.Get())))
				return false;
		} else if (before->GetBufferSize() != after->second->GetBufferSize() || (before->GetBufferSize() &&
			memcmp(before->GetBufferPointer(), after->second->GetBufferPointer(), before->GetBufferSize()))) {
			return false;
		}
	}
	return std::none_of(edited.begin(), edited.end(), [&](const auto &part) {
		return !RegeneratedPart(part.first) && !original.contains(part.first);
	});
}

ComPtr<IDxcValidator> SigningValidator()
{
	const auto sign = DX12DxilToolFactory(true);
	ComPtr<IDxcValidator> validator;
	ComPtr<IDxcVersionInfo> version;
	UINT32 flags = 0;
	if (!sign || FAILED(sign(CLSID_DxcValidator, IID_PPV_ARGS(&validator))) ||
		FAILED(validator.As(&version)) || FAILED(version->GetFlags(&flags)) || (flags & DxcVersionInfoFlags_Internal))
		return {};
	return validator;
}

bool RetailSignature(std::span<const uint8_t> bytes)
{
	// Zero is unsigned. DXIL reserves the all-2 digest for preview bypass.
	return bytes.size() >= 20 &&
		!std::all_of(bytes.begin() + 4, bytes.begin() + 20, [](uint8_t b) { return b == 0; }) &&
		!std::all_of(bytes.begin() + 4, bytes.begin() + 20, [](uint8_t b) { return b == 2; });
}
}

Microsoft::WRL::ComPtr<IDxcBlob> DX12AssembleDxilReplacement(std::span<const uint8_t> original,
	std::string_view listing, std::string &diagnostics, std::string_view originalListing,
	int configuredIniParamsRegister)
{
	const auto create = DX12DxilToolFactory();
	const auto validator = SigningValidator();
	ComPtr<IDxcUtils> utils;
	ComPtr<IDxcAssembler> assembler;
	ComPtr<IDxcContainerReflection> reflection;
	ComPtr<IDxcContainerBuilder> builder;
	if (!create || !validator || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
		FAILED(create(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler))) ||
		FAILED(create(CLSID_DxcContainerReflection, IID_PPV_ARGS(&reflection))) ||
		FAILED(create(CLSID_DxcContainerBuilder, IID_PPV_ARGS(&builder)))) {
		diagnostics = "DXC assembler, container tools or external signing validator unavailable";
		return {};
	}
	ComPtr<IDxcBlobEncoding> text, game;
	Parts before, after;
	std::string gameModel, patchModel;
	if (original.size() > UINT32_MAX || listing.size() > UINT32_MAX ||
		FAILED(utils->CreateBlobFromPinned(original.data(), static_cast<UINT32>(original.size()), DXC_CP_ACP, &game)) ||
		FAILED(utils->CreateBlobFromPinned(listing.data(), static_cast<UINT32>(listing.size()), DXC_CP_UTF8, &text)) ||
		!ReadParts(reflection.Get(), game.Get(), before) ||
		!dx12_shader_parse::GetDxilShaderModel(original.data(), original.size(), &gameModel)) {
		diagnostics = "invalid game container or listing";
		return {};
	}
	ComPtr<IDxcOperationResult> op;
	auto hr = assembler->AssembleToContainer(text.Get(), &op);
	const auto assembled = Finish(hr, op, "DXIL assembly failed", diagnostics);
	if (!assembled)
		return {};
	if (!ReadParts(reflection.Get(), assembled.Get(), after) ||
		!dx12_shader_parse::GetDxilShaderModel(assembled->GetBufferPointer(), assembled->GetBufferSize(), &patchModel) ||
		gameModel != patchModel) {
		diagnostics = "edited shader changes its profile or cannot preserve the game container interface";
		return {};
	}
	std::vector<D3D12_SHADER_INPUT_BIND_DESC> addedBindings;
	if (!CompareResourceBindings(utils.Get(), before, after, configuredIniParamsRegister,
			addedBindings, originalListing, listing)) {
		diagnostics = "edited shader changes resource bindings or their view layout, or reflection failed";
		return {};
	}
	if (FAILED(builder->Load(assembled.Get())) ||
		!PreserveParts(builder.Get(), before, after, addedBindings)) {
		diagnostics = "edited shader changes its profile or cannot preserve the game container interface";
		return {};
	}
	hr = builder->SerializeContainer(op.ReleaseAndGetAddressOf());
	const auto container = Finish(hr, op, "DXIL container serialization failed", diagnostics);
	if (!container)
		return {};
	hr = validator->Validate(container.Get(), DxcValidatorFlags_Default, op.ReleaseAndGetAddressOf());
	auto signedContainer = Finish(hr, op, "DXIL validation failed", diagnostics);
	if (signedContainer) {
		// An unsigned container can be accepted in developer mode but rejected by a retail driver.
		const auto *data = static_cast<const uint8_t *>(signedContainer->GetBufferPointer());
		if (!RetailSignature({data, signedContainer->GetBufferSize()})) {
			diagnostics = "DXIL validator returned a container without a retail signature";
			return {};
		}
	}
	return signedContainer;
}

bool DX12ValidateCachedDxilReplacement(std::span<const uint8_t> original, std::span<const uint8_t> cached,
	int configuredIniParamsRegister)
{
	std::string gameModel, patchModel;
	if (original.size() > UINT32_MAX || cached.size() > UINT32_MAX || !RetailSignature(cached) ||
		(original.size() == cached.size() && !memcmp(original.data(), cached.data(), cached.size())) ||
		!dx12_shader_parse::GetDxilShaderModel(original.data(), original.size(), &gameModel) ||
		!dx12_shader_parse::GetDxilShaderModel(cached.data(), cached.size(), &patchModel) || gameModel != patchModel)
		return false;
	const auto create = DX12DxilToolFactory();
	const auto validator = SigningValidator();
	ComPtr<IDxcUtils> utils;
	ComPtr<IDxcContainerReflection> reflection;
	ComPtr<IDxcBlobEncoding> game, copy;
	Parts before, after;
	std::vector<D3D12_SHADER_INPUT_BIND_DESC> addedBindings;
	if (!create || !validator || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
		FAILED(create(CLSID_DxcContainerReflection, IID_PPV_ARGS(&reflection))) ||
		FAILED(utils->CreateBlobFromPinned(original.data(), static_cast<UINT32>(original.size()), DXC_CP_ACP, &game)) ||
		FAILED(utils->CreateBlob(cached.data(), static_cast<UINT32>(cached.size()), DXC_CP_ACP, &copy)) ||
		!ReadParts(reflection.Get(), game.Get(), before) || !ReadParts(reflection.Get(), copy.Get(), after) ||
		!CompareResourceBindings(utils.Get(), before, after, configuredIniParamsRegister, addedBindings) ||
		!PreserveParts(nullptr, before, after, addedBindings))
		return false;
	// The validator can preserve a preexisting digest. Re-sign a private unsigned
	// copy and require an exact match before publishing any cached group or bytes.
	memset(static_cast<uint8_t *>(copy->GetBufferPointer()) + 4, 0, 16);
	ComPtr<IDxcOperationResult> op;
	const auto hr = validator->Validate(copy.Get(), DxcValidatorFlags_Default, &op);
	std::string diagnostics;
	const auto verified = Finish(hr, op, "cached DXIL validation failed", diagnostics);
	return verified && verified->GetBufferSize() == cached.size() &&
		!memcmp(verified->GetBufferPointer(), cached.data(), cached.size());
}

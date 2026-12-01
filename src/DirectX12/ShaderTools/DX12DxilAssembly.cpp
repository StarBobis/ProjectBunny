#include "DX12DxilDisassembly.h"
#include "DX12ShaderModelParse.h"
#include <algorithm>
#include <map>

namespace {
using Microsoft::WRL::ComPtr;
using Parts = std::map<UINT32, ComPtr<IDxcBlob>>;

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
	return kind == DXC_PART_DXIL || kind == DXC_PART_REFLECTION_DATA || kind == DXC_PART_SHADER_HASH;
}

// F9 text omits root signatures and private data. Everything else outside
// the regenerated program, reflection and hash must survive byte-for-byte.
// A finished cache record has no builder and must already contain both parts.
bool PreserveParts(IDxcContainerBuilder *builder, const Parts &original, const Parts &edited)
{
	for (const auto &[kind, before] : original) {
		if (RegeneratedPart(kind))
			continue;
		const auto after = edited.find(kind);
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
	std::string_view listing, std::string &diagnostics)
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
		gameModel != patchModel || FAILED(builder->Load(assembled.Get())) ||
		!PreserveParts(builder.Get(), before, after)) {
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

bool DX12ValidateCachedDxilReplacement(std::span<const uint8_t> original, std::span<const uint8_t> cached)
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
	if (!create || !validator || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
		FAILED(create(CLSID_DxcContainerReflection, IID_PPV_ARGS(&reflection))) ||
		FAILED(utils->CreateBlobFromPinned(original.data(), static_cast<UINT32>(original.size()), DXC_CP_ACP, &game)) ||
		FAILED(utils->CreateBlob(cached.data(), static_cast<UINT32>(cached.size()), DXC_CP_ACP, &copy)) ||
		!ReadParts(reflection.Get(), game.Get(), before) || !ReadParts(reflection.Get(), copy.Get(), after) ||
		!PreserveParts(nullptr, before, after))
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

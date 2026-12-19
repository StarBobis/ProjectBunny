#include "DX12ShaderReflection.h"
#include "DX12DxilDisassembly.h"

#include <Windows.h>
#include <unordered_map>

namespace {

SRWLOCK gShaderReflectionLock = SRWLOCK_INIT;
std::unordered_map<uint64_t, std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout>> gShaderLayouts;

bool NeedsDxilDisassemblySupplement(const void *bytecode, size_t bytecodeLength,
	const dx12_shader_reflection::ShaderResourceLayout &layout)
{
	const auto *bytes = static_cast<const uint8_t *>(bytecode);
	const uint8_t *dxilPayload = nullptr;
	size_t dxilSize = 0;
	if (!dx12_shader_reflection::detail::FindDxbcChunk(
			bytes, bytecodeLength, dx12_shader_parse::MakeFourCC('D', 'X', 'I', 'L'),
			&dxilPayload, &dxilSize))
		return false;
	if (layout.cbRange.count > 0)
		return true;
	for (const auto &s : layout.srvSlots) {
		if (s.type == dx12_shader_reflection::SrvBindingType::Structured && s.stride == 0)
			return true;
	}
	return false;
}

} // namespace

void DX12RegisterShaderResourceLayout(uint64_t shaderHash, const void *bytecode, size_t bytecodeLength)
{
	if (!shaderHash || !bytecode || !bytecodeLength)
		return;

	AcquireSRWLockShared(&gShaderReflectionLock);
	const bool exists = gShaderLayouts.find(shaderHash) != gShaderLayouts.end();
	ReleaseSRWLockShared(&gShaderReflectionLock);
	if (exists)
		return;

	auto parsed = std::make_shared<dx12_shader_reflection::ShaderResourceLayout>();
	if (!dx12_shader_reflection::ParseShaderResourceLayout(bytecode, bytecodeLength, parsed.get())) {
		parsed.reset();
	} else if (NeedsDxilDisassemblySupplement(bytecode, bytecodeLength, *parsed)) {
		const auto listing = DX12DisassembleDxil(
			{ static_cast<const uint8_t *>(bytecode), bytecodeLength });
		if (listing && listing->GetStringPointer() && listing->GetStringLength() > 0) {
			dx12_shader_reflection::detail::SupplementDxilSlotDetailsFromListing(
				{ listing->GetStringPointer(), listing->GetStringLength() }, parsed.get());
		}
	}

	AcquireSRWLockExclusive(&gShaderReflectionLock);
	gShaderLayouts.emplace(shaderHash, std::move(parsed));
	ReleaseSRWLockExclusive(&gShaderReflectionLock);
}

std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout> DX12GetShaderResourceLayout(uint64_t shaderHash)
{
	if (!shaderHash)
		return {};
	AcquireSRWLockShared(&gShaderReflectionLock);
	const auto it = gShaderLayouts.find(shaderHash);
	auto result = (it != gShaderLayouts.end()) ? it->second : nullptr;
	ReleaseSRWLockShared(&gShaderReflectionLock);
	return result;
}

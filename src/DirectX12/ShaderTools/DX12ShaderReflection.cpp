#include "DX12ShaderReflection.h"

#include <Windows.h>
#include <unordered_map>

namespace {

SRWLOCK gShaderReflectionLock = SRWLOCK_INIT;
std::unordered_map<uint64_t, std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout>> gShaderLayouts;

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
	if (!dx12_shader_reflection::ParseShaderResourceLayout(bytecode, bytecodeLength, parsed.get()))
		parsed.reset();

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

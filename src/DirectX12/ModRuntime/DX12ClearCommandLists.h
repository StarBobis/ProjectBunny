#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <string>
#include <unordered_map>

namespace Bunny {
class IniDocument;
struct CommandFrameLimits;
class DX12CustomShaderElementSpec;
}

using DX12CustomShaderElementMap = std::unordered_map<std::wstring, Bunny::DX12CustomShaderElementSpec>;

enum class DX12ClearEventKind : uint8_t
{
	RenderTargetView = 0,
	DepthStencilView = 1,
	UnorderedAccessViewUint = 2,
	UnorderedAccessViewFloat = 3,
	Count = 4
};

inline std::atomic<uint8_t> gDX12ActiveClearEventMask{ 0 };

inline bool DX12HasActiveClearEvent(DX12ClearEventKind kind)
{
	return (gDX12ActiveClearEventMask.load(std::memory_order_relaxed) &
		static_cast<uint8_t>(1u << static_cast<uint8_t>(kind))) != 0;
}

struct DX12ClearEventPrograms;
struct DX12ClearEventInvocation;

struct DX12ClearEventInvocationDeleter
{
	void operator()(DX12ClearEventInvocation *invocation) const;
};

using DX12ClearEventHandle = std::unique_ptr<DX12ClearEventInvocation, DX12ClearEventInvocationDeleter>;

std::shared_ptr<const DX12ClearEventPrograms> DX12CompileClearEventPrograms(
	const Bunny::IniDocument &ini,
	const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits);

void DX12PublishClearEventProgramsLocked(std::shared_ptr<const DX12ClearEventPrograms> programs);

// Runs the pre phase of [ClearRenderTargetView] / [ClearDepthStencilView] /
// [ClearUnorderedAccessViewUint] / [ClearUnorderedAccessViewFloat].
// Returns true when `handling = skip` requested skipping the native Clear call.
bool DX12RunClearEventPre(
	DX12ClearEventKind kind,
	ID3D12GraphicsCommandList *commandList,
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
	ID3D12Resource *uavResource,
	DX12ClearEventHandle &outInvocation);

void DX12RunClearEventPost(DX12ClearEventHandle &invocation);

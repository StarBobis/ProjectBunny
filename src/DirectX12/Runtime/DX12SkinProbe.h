#pragma once

// On-demand multi-frame runtime skinning lineage probe.
// Works natively with [DX12Gates] descriptor_native_palette_views = 1 (zero restarts,
// zero global descriptor tracking). Gated on the hot path by DX12Mcp::SkinProbeActive.

#include <d3d12.h>
#include <cstdint>
#include <string>
#include <string_view>

class DX12SimulateContext;

namespace DX12SkinProbe
{
void ObserveDispatch(
	ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime,
	UINT groupsX,
	UINT groupsY,
	UINT groupsZ);

void ObserveDrawIndexed(
	ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime,
	UINT indexCount,
	UINT instanceCount,
	UINT firstIndex,
	INT baseVertex,
	UINT firstInstance);

void TickPresent();
void Clear();

std::string Arm(unsigned frames);
std::string Status();
std::string Results(UINT64 probeId, std::string_view section, unsigned offset);
}

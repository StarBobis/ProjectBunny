#pragma once

#include "Core/DX12DirectDrawConfig.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

// The recording gates can change at runtime. Read-side completeness also
// requires that every earlier write on the device was observed.
#define DX12_STAGE_GATES(X) \
	X(ModLoad, mod_load, 0) \
	X(ModExecute, mod_execute, Bit(Gate::ModLoad)) \
	X(ModConstants, mod_constants, Bit(Gate::ModExecute)) \
	X(ModKeys, mod_keys, Bit(Gate::ModExecute)) \
	X(ModPresent, mod_present, Bit(Gate::ModExecute)) \
	X(ModShaderPso, mod_shader_pso, Bit(Gate::ModExecute)) \
	X(ModDrawMatch, mod_draw_match, Bit(Gate::ModExecute)) \
	X(ModDrawCommands, mod_draw_commands, Bit(Gate::ModDrawMatch)) \
	X(ModDrawApply, mod_draw_apply, Bit(Gate::ModDrawCommands)) \
	X(ModDrawPost, mod_draw_post, Bit(Gate::ModDrawApply)) \
	X(ModDispatch, mod_dispatch, Bit(Gate::ModExecute)) \
	X(ModPreskinProbe, mod_preskin_probe, Bit(Gate::ModDispatch)) \
	X(ModPreskinApply, mod_preskin_apply, Bit(Gate::ModPreskinProbe)) \
	X(ModPreskinPreload, mod_preskin_preload, Bit(Gate::ModPreskinApply)) \
	X(ModCustomCompute, mod_custom_compute, Bit(Gate::ModExecute)) \
	X(ModResourceViews, mod_resource_views, Bit(Gate::ModExecute)) \
	X(ModStaticIa, mod_static_ia, Bit(Gate::ModExecute)) \
	X(ModStaticSrv, mod_static_srv, Bit(Gate::ModExecute)) \
	X(ModDrawSrv, mod_draw_srv, Bit(Gate::ModExecute)) \
	X(ModDrawSrvDirect, mod_draw_srv_direct, Bit(Gate::ModDrawSrv)) \
	X(ModDrawSrvLegacy, mod_draw_srv_legacy, Bit(Gate::ModDrawSrv)) \
	X(ModDrawSrvStrict, mod_draw_srv_direct_strict, Bit(Gate::ModDrawSrvDirect)) \
	X(DescriptorHeap, descriptor_heap, 0) \
	X(DescriptorLogical, descriptor_logical, Bit(Gate::DescriptorHeap)) \
	X(DescriptorCbv, descriptor_cbv, Bit(Gate::DescriptorLogical)) \
	X(DescriptorSrv, descriptor_srv, Bit(Gate::DescriptorLogical)) \
	X(DescriptorUav, descriptor_uav, Bit(Gate::DescriptorLogical)) \
	X(DescriptorRtv, descriptor_rtv, Bit(Gate::DescriptorLogical)) \
	X(DescriptorDsv, descriptor_dsv, Bit(Gate::DescriptorLogical)) \
	X(DescriptorSampler, descriptor_sampler, Bit(Gate::DescriptorLogical)) \
	X(DescriptorFeedback, descriptor_feedback, Bit(Gate::DescriptorLogical)) \
	X(DescriptorCopyRanges, descriptor_copy_ranges, Bit(Gate::DescriptorLogical)) \
	X(DescriptorCopySimple, descriptor_copy_simple, Bit(Gate::DescriptorLogical)) \
	X(DescriptorReuse, descriptor_version_probe, Bit(Gate::DescriptorLogical)) \
	X(DescriptorHistory, descriptor_history, Bit(Gate::DescriptorLogical)) \
	X(DescriptorMirror, descriptor_mirror, Bit(Gate::DescriptorHeap)) \
	X(MirrorWrites, mirror_writes, Bit(Gate::DescriptorMirror)) \
	X(MirrorCbv, mirror_cbv, Bit(Gate::MirrorWrites)) \
	X(MirrorSrv, mirror_srv, Bit(Gate::MirrorWrites)) \
	X(MirrorUav, mirror_uav, Bit(Gate::MirrorWrites)) \
	X(MirrorFeedback, mirror_feedback, Bit(Gate::MirrorWrites)) \
	X(MirrorCopyRanges, mirror_copy_ranges, Bit(Gate::DescriptorMirror)) \
	X(MirrorCopySimple, mirror_copy_simple, Bit(Gate::DescriptorMirror)) \
	X(MirrorDeferCbv, mirror_defer_cbv, Bit(Gate::MirrorCbv) | Bit(Gate::DescriptorCbv)) \
	X(TextureHashEager, texture_hash_eager, 0) \
	X(NativePaletteViews, descriptor_native_palette_views, Bit(Gate::DescriptorHeap)) \
	X(ModDrawFixedIndexed, mod_draw_fixed_indexed, Bit(Gate::ModDrawApply)) \
	X(ModDrawReuseSrvRows, mod_draw_reuse_srv_rows, Bit(Gate::ModDrawApply)) \
	X(ModDrawIndexFallbackCache, mod_draw_index_fallback_cache, Bit(Gate::ModDrawMatch)) \
	X(ModActiveNamespacePreload, mod_active_namespace_preload, Bit(Gate::ModExecute))

namespace DX12StageGates
{
enum class Gate {
#define DX12_GATE_ENUM(id, name, requiresMask) id,
	DX12_STAGE_GATES(DX12_GATE_ENUM)
#undef DX12_GATE_ENUM
	Count
};

constexpr uint64_t Bit(Gate gate) { return uint64_t{1} << static_cast<unsigned>(gate); }
static_assert(static_cast<unsigned>(Gate::Count) < 64);
inline constexpr uint64_t All = Bit(Gate::Count) - 1;
inline constexpr uint64_t LogicalContinuous = uint64_t{1} << 62;
inline constexpr uint64_t MirrorContinuous = uint64_t{1} << 63;
inline constexpr uint64_t MirrorMayContainDeferredCbv = uint64_t{1} << 61;
inline constexpr uint64_t LogicalViewsContinuous = uint64_t{1} << 60;
inline constexpr uint64_t NativePalettePolicy = uint64_t{1} << 59;
static_assert(All < NativePalettePolicy);

struct GateSpec
{
	Gate id;
	std::wstring_view ini;
	std::string_view name;
	uint64_t requiresMask;
};

inline constexpr auto Specs = std::to_array<GateSpec>({
#define DX12_GATE_WIDEN_LITERAL(literal) L##literal
#define DX12_GATE_WIDEN(literal) DX12_GATE_WIDEN_LITERAL(literal)
#define DX12_GATE_SPEC(id, name, requiresMask) {Gate::id, DX12_GATE_WIDEN(#name), #name, requiresMask},
	DX12_STAGE_GATES(DX12_GATE_SPEC)
#undef DX12_GATE_SPEC
#undef DX12_GATE_WIDEN
#undef DX12_GATE_WIDEN_LITERAL
});
#undef DX12_STAGE_GATES

inline constexpr uint64_t LogicalSet = Bit(Gate::DescriptorCbv) | Bit(Gate::DescriptorSrv) |
	Bit(Gate::DescriptorUav) | Bit(Gate::DescriptorRtv) | Bit(Gate::DescriptorDsv) |
	Bit(Gate::DescriptorSampler) | Bit(Gate::DescriptorFeedback) |
	Bit(Gate::DescriptorCopyRanges) | Bit(Gate::DescriptorCopySimple);
inline constexpr uint64_t LogicalViewSet = LogicalSet & ~Bit(Gate::DescriptorCbv);
inline constexpr uint64_t MirrorSet =
	Bit(Gate::MirrorCbv) | Bit(Gate::MirrorSrv) | Bit(Gate::MirrorUav) | Bit(Gate::MirrorFeedback) |
	Bit(Gate::MirrorCopyRanges) | Bit(Gate::MirrorCopySimple);

inline constexpr uint64_t Default = All & ~(Bit(Gate::ModDrawSrvStrict) | Bit(Gate::NativePaletteViews));
inline std::atomic<uint64_t> requested{Default};
inline std::atomic<uint64_t> effective{Default | LogicalContinuous | LogicalViewsContinuous | MirrorContinuous};

inline bool Enabled(Gate gate) { return (effective.load(std::memory_order_relaxed) & Bit(gate)) != 0; }
inline bool Requested(Gate gate) { return (requested.load(std::memory_order_relaxed) & Bit(gate)) != 0; }
inline bool DescriptorWriteWork(Gate logical, Gate mirror)
{
	const auto mask = Bit(logical) | Bit(mirror);
	return (effective.load(std::memory_order_relaxed) & mask) != 0;
}

inline bool CompleteLogical()
{
	return (effective.load(std::memory_order_relaxed) & LogicalContinuous) != 0;
}

// View consumers can continue after CBV coverage is dropped. A skipped CBV
// write still removes any previous view from the same heap slot.
inline bool CompleteLogicalViews()
{
	return (effective.load(std::memory_order_relaxed) & LogicalViewsContinuous) != 0;
}

inline bool CompleteMirror()
{
	return (effective.load(std::memory_order_relaxed) & MirrorContinuous) != 0;
}

template<class Ini>
void Configure(const Ini &ini, bool huntingHudOnly, bool reload = false)
{
	uint64_t chosen = Default;
	if (huntingHudOnly)
		chosen &= ~(Bit(Gate::ModLoad) | Bit(Gate::DescriptorHeap));
	for (const auto &spec : Specs) {
		bool value;
		if (ini.GetBool(L"DX12Gates", spec.ini.data(), &value))
			chosen = value ? chosen | Bit(spec.id) : chosen & ~Bit(spec.id);
	}

	const uint64_t previous = effective.load(std::memory_order_relaxed);
	uint64_t active = chosen;
	const uint64_t paletteViews = Bit(Gate::NativePaletteViews);
	const bool palettePolicy = reload ? (previous & NativePalettePolicy) != 0 : (chosen & paletteViews) != 0;
	active &= ~paletteViews;
	// A reload cannot recreate the original descriptor layout or recover views
	// overwritten while heap tracking was disabled.
	if (palettePolicy) {
		active |= NativePalettePolicy;
		active &= ~Bit(Gate::DescriptorLogical);
		if (!reload || (previous & paletteViews))
			active |= paletteViews;
	}
	// Specs are ordered with parents first, so deleting a parent also deletes
	// every nested stage in the same pass.
	for (const auto &spec : Specs)
		if ((active & spec.requiresMask) != spec.requiresMask)
			active &= ~Bit(spec.id);

	const bool logicalViews = (active & LogicalViewSet) == LogicalViewSet &&
		(!reload || (previous & LogicalViewsContinuous) != 0);
	const bool logical = logicalViews && (active & Bit(Gate::DescriptorCbv)) &&
		(!reload || (previous & LogicalContinuous) != 0);
	// A deferred CBV in an existing mirror is backed by the logical table.
	const bool previouslyDeferred = reload && (previous & MirrorMayContainDeferredCbv) != 0;
	const bool mirror = (active & MirrorSet) == MirrorSet &&
		(!reload || (previous & MirrorContinuous) != 0) &&
		(!previouslyDeferred || logical);
	if (logical)
		active |= LogicalContinuous;
	else {
		if (!(active & paletteViews))
			active &= ~Bit(Gate::ModStaticSrv);
		active &= ~(Bit(Gate::ModPreskinApply) | Bit(Gate::ModPreskinPreload) |
			Bit(Gate::MirrorDeferCbv));
	}
	if (logicalViews)
		active |= LogicalViewsContinuous;
	else {
		active &= ~Bit(Gate::DescriptorHistory);
		if (!(active & paletteViews))
			active &= ~Bit(Gate::ModPreskinProbe);
	}
	if (mirror)
		active |= MirrorContinuous;
	else
		active &= ~(Bit(Gate::ModPreskinApply) | Bit(Gate::ModPreskinPreload));
	if ((!logical && !(active & paletteViews)) || !mirror)
		active &= ~Bit(Gate::ModDrawSrvLegacy);
	if (!DX12DirectDraw::reserveSlotsAtCreation.load(std::memory_order_relaxed))
		active &= ~(Bit(Gate::ModDrawSrvDirect) | Bit(Gate::ModDrawSrvStrict));
	if (!(active & (Bit(Gate::ModDrawSrvDirect) | Bit(Gate::ModDrawSrvLegacy))))
		active &= ~Bit(Gate::ModDrawSrv);
	if (mirror && (previouslyDeferred || (active & Bit(Gate::MirrorDeferCbv)) != 0))
		active |= MirrorMayContainDeferredCbv;
	requested.store(chosen, std::memory_order_relaxed);
	effective.store(active, std::memory_order_relaxed);
}

inline bool SetModKeysEnabled(bool enabled)
{
	const uint64_t bit = Bit(Gate::ModKeys);
	uint64_t req = requested.load(std::memory_order_relaxed);
	while (!requested.compare_exchange_weak(req, enabled ? (req | bit) : (req & ~bit), std::memory_order_relaxed)) {}

	uint64_t eff = effective.load(std::memory_order_relaxed);
	while (true) {
		const bool canEnable = enabled && ((eff & Bit(Gate::ModExecute)) != 0);
		const uint64_t next = canEnable ? (eff | bit) : (eff & ~bit);
		if (effective.compare_exchange_weak(eff, next, std::memory_order_acq_rel, std::memory_order_relaxed))
			return (next & bit) != 0;
	}
}
}

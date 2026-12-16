#pragma once

// Texture-override matching: resolve which override applies to a draw's target
// and build the SRV bindings a replacement needs.
//
// This is the interface of ModRuntime/DX12TextureOverrideMatching.cpp. Those
// declarations used to sit in the middle of ModRuntime/DX12ModRuntimeInternal.h
// - the faux translation unit that splices fragments together at fixed lines -
// so a caller could only use them if it happened to be spliced in after that
// point.
//
// Include Core/DX12ModState.h (or its umbrella Core/DX12Core.h) for the state
// types; this header only owns the matching module's entry points.
#include "../Config/DX12Config.h"
#include "../DX12Core.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

// Ownership-taking variant of the published execution snapshot, for callers
// that must hold it beyond the current query (e.g. executor member caches). One
// refcount copy from the TLS cache; NOT for per-draw hot paths.
inline std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot>
SnapshotCommandExecutionRuntimeShared()
{
	return CommandExecutionRuntimeSnapshotTlsRef();
}

// Does any command list in the snapshot have a pre/post runtime effect? Gates
// whether a named command list needs to be walked at all.
bool CommandListRuntimeEffectLocked(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::wstring &name);
bool CommandListRuntimeEffectLocked(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::wstring &name,
	bool includePost);

bool CommandListRuntimeEffect(
	const std::wstring &name, bool includePost);

void AppendResolvedDescriptorPrefilterSectionIds(
	const std::vector<DX12TriggeredTextureOverride> &source,
	std::vector<uint32_t> *sectionIds);

// Cheap pre-test: are there any resolved descriptor-prefilter candidates for
// this draw shape at all? False lets the caller skip collecting section ids.
bool HasPotentialResolvedDescriptorPrefilterCandidates(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount);

void CollectResolvedDescriptorPrefilterSectionIds(
	const DX12CommandExecutionRuntimeSnapshot &snapshot,
	uint32_t vertexCount,
	uint32_t indexCount,
	std::vector<uint32_t> *sectionIds);

// Which descriptor range type a command-list target kind maps to, and whether a
// binding matches that target at all.
D3D12_DESCRIPTOR_RANGE_TYPE DescriptorRangeTypeForTarget(
	Bunny::CommandListTargetKind kind);

bool DescriptorBindingMatchesTarget(
	const DX12CurrentShaderResourceBinding &binding,
	const Bunny::CommandListTarget &target);

// The returned binding belongs to the supplied vector and was observed in the current tracking epoch.
const DX12CurrentShaderResourceBinding *DX12FindObservedBinding(ID3D12GraphicsCommandList *list,
	Bunny::CommandListShaderStage stage, UINT slot, D3D12_DESCRIPTOR_RANGE_TYPE type,
	const DX12SimulateContext *state, std::vector<DX12CurrentShaderResourceBinding> &bindings);

// Root addresses describe a live allocation, which may change without a rebind.
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireObservedBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 address, DX12BufferResourceSummary &allocation);

struct DX12ComputeResourceRef;
class DX12CustomComputeSession;

// Evaluate a slot without executing the matching TextureOverride command lists.
struct DX12TextureFilterQuery {
	const DX12CommandExecutionRuntimeSnapshot &snapshot;
	const Bunny::CommandListTarget &target;
	const DrawCallParameters &call;
	bool candidateOnly;

	float Unbound() const { return candidateOnly ? 0.0f : -0.0f; }
	float Resolved(const std::vector<DX12ResolvedGraphicsSrvBinding> &bindings) const;
	float Observed(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12ComputeResourceRef *assignment = nullptr, const DX12CustomComputeSession *session = nullptr,
		UINT64 generation = 0) const;
	std::optional<float> AssignedCompute(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12SimulateContext &state, const DX12CurrentShaderResourceBinding &original,
		const DX12ComputeResourceRef &assignment, const DX12CustomComputeSession *session, UINT64 generation) const;
};

// Find the texture overrides that match a command-list target for this draw.
bool TextureOverrideMatchesDrawContext(
	const Bunny::TextureOverrideConfig &config,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance);

bool FindTargetTextureOverride(
	ID3D12GraphicsCommandList *commandList,
	const DX12IaHashState &iaState, const Bunny::CommandListTarget &target,
	uint32_t vertexCount, uint32_t indexCount, uint32_t instanceCount,
	uint32_t firstVertex, uint32_t firstIndex, uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches,
	const std::vector<DX12CurrentShaderResourceBinding> *preResolvedGraphicsSrvs = nullptr);

DX12ResolvedGraphicsSrvBinding ResolveTextureViewBinding(const Bunny::CommandListTarget &target, const DX12TextureView &view);

struct DX12LoadedSrvView
{
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = {};
	UINT stride = 0, elements = 0;
};

struct DX12AssignedDescriptor {
	std::vector<DX12ResolvedGraphicsSrvBinding> bindings;
	std::shared_ptr<const DX12TextureView> texture;
	DX12LoadedSrvView srv;
};

// Keep the original view alive until the slot is changed or the executor is reset.
bool BuildResolvedDescriptorBindingsForResourceOverride(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &target,
	const std::wstring &resourceName,
	DX12AssignedDescriptor &assigned, std::wstring *selectedName = nullptr, bool resolvedName = false);

// Resolve the command list's current graphics SRV bindings into replacement
// bindings, and cache the result on the runtime state for the descriptor query
// serial so repeated draws on the same bindings skip the work.
void ResolveGraphicsSrvBindings(
	bool needHashes,
	ID3D12GraphicsCommandList *commandList,
	ID3D12Device *cachedDevice,
	std::span<const DX12CurrentShaderResourceBinding> bindings,
	std::vector<DX12ResolvedGraphicsSrvBinding> *resolvedBindings);

class DX12GraphicsSrvCacheKey;
DX12GraphicsSrvCacheKey GetGraphicsSrvCacheKey(const DX12SimulateContext &state, bool matchRootBuffers = false);

// Look up the texture overrides that match a resolved binding set.
bool FindDescriptorTextureOverridesFromResolvedBindings(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const Bunny::CommandListTarget &target,
	const std::vector<DX12ResolvedGraphicsSrvBinding> &resolvedBindings,
	uint32_t vertexCount,
	uint32_t indexCount,
	uint32_t instanceCount,
	uint32_t firstVertex,
	uint32_t firstIndex,
	uint32_t firstInstance,
	std::vector<DX12TextureOverrideMatch> *matches);

void AppendResolvedBindingsToDescriptorTextureOverrideCache(
	const DX12CommandExecutionRuntimeSnapshot *snapshot,
	const std::vector<DX12ResolvedGraphicsSrvBinding> &resolvedBindings,
	Bunny::CommandListTargetKind kind,
	bool compute,
	const std::vector<uint32_t> &allowedSectionIds,
	std::unordered_map<
		DX12TextureOverrideTargetCacheKey,
		std::vector<DX12TextureOverrideMatch>,
		DX12TextureOverrideTargetCacheKeyHash> *matchesByTarget);

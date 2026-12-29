#pragma once

// Published command-execution runtime snapshot.
//
// DX12ModRuntimeLoad.cpp builds one of these per reload and stores it
// atomically; recording threads read it instead of touching the mutable config
// maps. It used to be defined in ModRuntime/DX12ModRuntimeInternal.h - the faux
// translation unit that splices fragments together at fixed lines - so a header
// could only use it if it happened to be spliced in after that definition.
//
// Include Core/DX12ModState.h (or its umbrella Core/DX12Core.h).
#include "../Config/DX12Config.h"
#include "DX12CompiledPlans.h"
#include "DrawCallParameters.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <cwctype>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct CaseInsensitiveWStringHash
{
	using is_transparent = void;

	static wchar_t LowerAsciiFast(wchar_t ch) noexcept
	{
		return (ch >= L'A' && ch <= L'Z')
			? static_cast<wchar_t>(ch + (L'a' - L'A'))
			: ((ch < 128) ? ch : static_cast<wchar_t>(std::towlower(ch)));
	}

	size_t operator()(std::wstring_view value) const noexcept
	{
		UINT64 hash = 0xcbf29ce484222325ull;
		for (wchar_t ch : value) {
			hash ^= static_cast<UINT64>(LowerAsciiFast(ch));
			hash *= 0x100000001b3ull;
		}
		return static_cast<size_t>(hash);
	}
};

struct CaseInsensitiveWStringEqual
{
	using is_transparent = void;

	bool operator()(std::wstring_view lhs, std::wstring_view rhs) const noexcept
	{
		if (lhs.size() != rhs.size())
			return false;
		for (size_t i = 0; i < lhs.size(); ++i) {
			if (CaseInsensitiveWStringHash::LowerAsciiFast(lhs[i]) !=
				CaseInsensitiveWStringHash::LowerAsciiFast(rhs[i]))
				return false;
		}
		return true;
	}
};

// A [TextureOverride] section that the draw-time matcher selected, carrying the
// few flags the executor needs. Every member is a scalar, so the implicit
// copy/move operations are correct and must not be written out: the four
// hand-written special members that used to be here copied these same eight
// fields one by one, which is exactly what the compiler generates, and their
// presence implied a resource-owning type that this is not.
class DX12TriggeredTextureOverride
{
public:
	const Bunny::TextureOverrideConfig *config = nullptr;
	uint32_t sectionId = 0;
	bool preRuntimeEffect = true;
	bool postRuntimeEffect = true;
	bool indexBuffer = false;
	uint32_t vertexSlot = 0;
	bool executeCommands = false;
	bool executeDrawActions = true;
};

// The enclosing maps already matched the exact index range and IB hash.
// Keep the original order for overlapping rules and runtime predicates.
class DX12IndependentIndexedBucket
{
public:
	void Add(const DX12TriggeredTextureOverride &candidate)
	{
		candidates.push_back(candidate);
		lookup = Lookup::Scan;
	}

	void BuildSelector() noexcept;

	template<class Matches>
	const DX12TriggeredTextureOverride *Select(const DrawCallParameters &call, Matches &&matches) const
	{
		if (lookup != Lookup::Scan) {
			const uint32_t slot = lookup == Lookup::Single ? 0 : call.FirstInstance - firstInstance;
			if (slot >= candidates.size())
				return nullptr;
			const auto &candidate = candidates[positions ? positions[slot] - 1 : slot];
			const auto &cfg = *candidate.config;
			if ((cfg.hasMatchInstanceCount && cfg.matchInstanceCount.value != call.InstanceCount) ||
				(cfg.hasMatchFirstVertex && cfg.matchFirstVertex.value != call.FirstVertex))
				return nullptr;
			return &candidate;
		}

		const DX12TriggeredTextureOverride *selected = nullptr;
		for (const auto &candidate : candidates) {
			if ((!selected || candidate.config->matchPriority > selected->config->matchPriority) &&
				matches(candidate))
				selected = &candidate;
		}
		return selected;
	}

private:
	enum class Lookup { Scan, Single, Dense };
	std::vector<DX12TriggeredTextureOverride> candidates;
	std::unique_ptr<uint32_t[]> positions;
	uint32_t firstInstance = 0;
	Lookup lookup = Lookup::Scan;
};


struct DX12NamedResourcePropertyConfig {
	std::wstring name;
	uint32_t width, height, arraySize, mipLevels;
	uint32_t stride;
	DXGI_FORMAT format;
	mutable uint32_t matchFormat = UINT32_MAX;
	uint32_t bindFlagsMask = 0;
	bool drawLocalAlias = false;

	uint32_t DeclaredProperty(migoto::ResourceProperty property) const
	{
		switch (property) {
		case migoto::ResourceProperty::ByteSize: return UINT32_MAX;
		case migoto::ResourceProperty::Stride: return ResourcePropertyResult::DeclaredStride(stride, format);
		case migoto::ResourceProperty::Width: return width;
		case migoto::ResourceProperty::Height: return height;
		case migoto::ResourceProperty::ArraySize: return arraySize;
		case migoto::ResourceProperty::MipLevels: return mipLevels;
		case migoto::ResourceProperty::Format: return format == DXGI_FORMAT_UNKNOWN ? UINT32_MAX : static_cast<uint32_t>(format);
		case migoto::ResourceProperty::BindFlags: return bindFlagsMask ? bindFlagsMask : UINT32_MAX;
		default: return UINT32_MAX;
		}
	}
};

struct DX12DrawOverrideGateConfig {
	std::vector<Bunny::CommandListTarget> slots;
	bool regionHashes = false;
};

class DX12CommandExecutionRuntimeSnapshot

{

public:
	DX12DrawOverrideGateConfig drawOverrideGate;
	std::vector<Bunny::CommandListTarget> autoCheckGraphicsSlots;
	std::vector<Bunny::CommandListTarget> autoCheckComputeSlots;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	std::unordered_map<std::wstring, DX12NamedResourcePropertyConfig> resourceProperties;
	bool hasDrawLocalAliases = false;
	std::unordered_set<std::wstring, CaseInsensitiveWStringHash, CaseInsensitiveWStringEqual> drawLocalAliasKeys;
	// Resource metadata is copied at assignment. The declarations and their storage live for this reload.
	bool tracksMatchFormat = false;

	uint32_t MatchFormat(const std::wstring &name) const
	{
		if (!tracksMatchFormat)
			return UINT32_MAX;
		const auto entry = resourceProperties.find(Bunny::IniDocumentText::ToLower(name));
		return entry == resourceProperties.end() ? UINT32_MAX :
			std::atomic_ref(entry->second.matchFormat).load(std::memory_order_relaxed);
	}

	void SetMatchFormat(const std::wstring &name, uint32_t value) const
	{
		if (!tracksMatchFormat)
			return;
		const auto entry = resourceProperties.find(Bunny::IniDocumentText::ToLower(name));
		if (entry != resourceProperties.end())
			std::atomic_ref(entry->second.matchFormat).store(value, std::memory_order_relaxed);
	}

	bool IsDrawLocalAlias(std::wstring_view name) const
	{
		return hasDrawLocalAliases && drawLocalAliasKeys.contains(name);
	}

	bool anyTextureOverridePreRuntimeEffect = false;
	bool anyTextureOverridePostRuntimeEffect = false;
	std::unordered_map<std::wstring, bool> commandListRuntimeEffect;
	std::unordered_map<std::wstring, bool> commandListPreRuntimeEffect;
	std::unordered_map<std::wstring, bool> commandListPostRuntimeEffect;
	std::unordered_set<std::wstring, CaseInsensitiveWStringHash, CaseInsensitiveWStringEqual> commandListProxyDestinations;
	std::unordered_map<std::wstring, std::shared_ptr<const Bunny::CommandListConfig>>
		commandLists;
	std::unordered_map<const Bunny::CommandListConfig *, DX12InterpretedTextureActionsPlan>
		commandListActionPlans;
	std::unordered_map<uint32_t, std::shared_ptr<const Bunny::TextureOverrideConfig>>
		textureOverridesBySectionId;
	std::unordered_map<uint32_t, std::vector<DX12TriggeredTextureOverride>>
		textureOverridesByHash;
	std::array<std::vector<DX12TriggeredTextureOverride>, Bunny::TextureDimensionMatch::UsageCount> textureOverridesByUsage;
	bool hasAnyDimensionRules = false;
	bool hasBufferDimensionRules = false;
	using IndexedOverridesByHash = std::unordered_map<uint32_t, DX12IndependentIndexedBucket>;
	static constexpr UINT64 IndexedRangeKey(UINT first, UINT count)
	{
		return (UINT64{first} << 32) | count;
	}
	std::unordered_map<UINT64, IndexedOverridesByHash>
		independentIndexedOverrides;
	std::array<UINT64, 128> independentIndexedRanges{};
	bool hasIndependentIndexedRanges = false;
	std::vector<DX12TriggeredTextureOverride>
		textureOverridesWithoutDrawContext;
	std::vector<DX12TriggeredTextureOverride>
		textureOverridesGenericDrawContext;
	std::vector<uint32_t>
		baseDescriptorPrefilterSectionIds;
	std::unordered_map<uint32_t, std::vector<DX12TriggeredTextureOverride>>
		textureOverridesByIndexCount;
	std::unordered_map<uint32_t, std::vector<DX12TriggeredTextureOverride>>
		textureOverridesByVertexCount;
	std::unordered_map<std::wstring, std::shared_ptr<const DX12CompiledCommandListPlan>>
		compiledCommandListPlans;
	std::unordered_map<std::wstring, std::shared_ptr<const DX12CompiledTextureOverridePlan>>
		compiledTextureOverridePlans;
	std::unordered_map<std::wstring, std::shared_ptr<const DX12CompiledShaderOverridePlan>>
		compiledShaderOverridePlans;
};

inline std::atomic<std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot>>
	gCommandExecutionRuntimeSnapshot;

// Publish generation for the snapshot above. Bumped (release) AFTER every
// store so readers can detect a reload with a single plain atomic UINT64
// load instead of touching the atomic<shared_ptr>.
inline std::atomic<UINT64> gCommandExecutionRuntimeSnapshotGeneration{ 0 };


// Thread-local snapshot cache. MSVC's std::atomic<std::shared_ptr> load is
// NOT lock-free: it goes through an internal spinlock pool, and every copy
// of the returned shared_ptr touches the shared control block
// (InterlockedIncrement/Decrement on one global cache line). IA texture
// override queries load this snapshot several times per draw per recording
// thread, which made both a global contention point - a DX11 single-thread
// assumption carried into the DX12 port. The snapshot only changes on mod
// reload, so keep one owning reference per thread and only pay the atomic
// shared_ptr load when the publish generation changes; steady-state reads
// are one acquire UINT64 load plus a raw pointer reuse, with no spinlock
// and no refcount traffic.
inline const std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> &
CommandExecutionRuntimeSnapshotTlsRef()
{	thread_local UINT64 tlsGeneration = 0;
	thread_local std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot>
		tlsSnapshot;

	const UINT64 published = gCommandExecutionRuntimeSnapshotGeneration.load(
		std::memory_order_acquire);
	if (published == tlsGeneration)
		return tlsSnapshot;
	// Reload path: the generation may be bumped again while the shared_ptr
	// load is in flight, so re-read it afterwards and retry on change to
	// keep the (generation, snapshot) pair consistent.
	for (;;) {
		const UINT64 before = gCommandExecutionRuntimeSnapshotGeneration.load(
			std::memory_order_acquire);
		std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> snapshot =
			gCommandExecutionRuntimeSnapshot.load(std::memory_order_acquire);
		const UINT64 after = gCommandExecutionRuntimeSnapshotGeneration.load(
			std::memory_order_acquire);
		if (before == after) {
			tlsSnapshot = std::move(snapshot);
			tlsGeneration = after;
			return tlsSnapshot;
		}
	}
}


inline std::shared_ptr<const DX12CommandExecutionRuntimeSnapshot> DX12MatchFormatSnapshot()
{
	const auto &snapshot = CommandExecutionRuntimeSnapshotTlsRef();
	return snapshot && snapshot->tracksMatchFormat ? snapshot : nullptr;
}

// Borrowed view of the published snapshot for the calling thread, or nullptr
// when none is published. Cheap: the TLS reference above already holds one
// owning reference per thread, so this is a pointer read once the generation is
// unchanged.
inline const DX12CommandExecutionRuntimeSnapshot *
LoadCommandExecutionRuntimeSnapshot()
{
	return CommandExecutionRuntimeSnapshotTlsRef().get();
}

#pragma once

#include "Core/DX12ModState.h"
#include <optional>

// Call with gModLock held exclusively. A query can be the first reference to
// a lazy slot. Existing declarations and their loaded resources stay intact.
inline void RegisterTexturePoolDefaultLocked(const std::wstring &name, const Bunny::ResourceConfig &resource)
{
	auto [config, inserted] = gModResources.try_emplace(name, resource);
	if (inserted)
		config->second.name = config->second.section = name;
}

inline std::optional<std::wstring> ResolvePoolQueryNameLocked(Bunny::FileTexturePool &pool,
	float index, uint32_t frameNo, float frameTime, bool currentGeneration)
{
	auto *root = pool.ResolveRoot();
	const auto slot = root->SelectSlot(index, false, false, frameNo, frameTime);
	if (root->IsFileTextureTemplate())
		return {};
	if (!slot && !root->UsesMissingTemplate(index, false, frameTime))
		return {};

	std::wstring name = L"\x1f" + root->name + L"[";
	name += slot ? std::to_wstring(*slot) : L"template";
	name += L']';
	// Incoming Constants can query a name before the registry is published.
	if (currentGeneration) {
		const auto published = gFileTexturePools.find(root->name);
		if (published != gFileTexturePools.end() && published->second.get() == root)
			RegisterTexturePoolDefaultLocked(name, root->resource);
	}
	return name;
}

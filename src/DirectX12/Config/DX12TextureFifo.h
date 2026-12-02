#pragma once

#include "IniFifoPool.h"
#include <memory>
#include <unordered_map>
#include <vector>

struct DX12TextureView;

namespace Bunny {

struct TextureFifoSlot {
	std::uint32_t key;
	// An unwritten slot reads its file default. A published null explicitly clears it.
	std::optional<std::shared_ptr<const DX12TextureView>> published;
};

// The runtime protects ownership and the published view together with gModLock.
class TextureFifo {
public:
	TextureFifo(unsigned size, bool allocateOnRead)
		: capacity(size), allocateOnRead(allocateOnRead), lastReplacement(size - 1) {}

	std::optional<std::size_t> Select(float id, bool write)
	{
		const auto selected = migoto::SelectFifoPoolSlot(id, capacity, lastReplacement, write || allocateOnRead,
			[&](std::uint32_t key, std::size_t &index) {
				const auto found = owners.find(key);
				if (found == owners.end())
					return false;
				index = found->second;
				return true;
			});
		if (!selected)
			return {};
		if (selected->claimed) {
			if (selected->index == slots.size())
				slots.push_back({selected->key, {}});
			else {
				auto &slot = slots[selected->index];
				owners.erase(slot.key);
				slot.key = selected->key;
			}
			owners.emplace(selected->key, selected->index);
		}
		return selected->index;
	}

	std::vector<TextureFifoSlot> slots;
private:
	unsigned capacity;
	bool allocateOnRead;
	std::size_t lastReplacement;
	std::unordered_map<std::uint32_t, std::size_t> owners;
};

}

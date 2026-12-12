#pragma once

#include "IniFifoPool.h"
#include <unordered_map>
#include <vector>

namespace Bunny {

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
			if (selected->index == keys.size())
				keys.push_back(selected->key);
			else {
				auto &key = keys[selected->index];
				owners.erase(key);
				key = selected->key;
			}
			owners.emplace(selected->key, selected->index);
		}
		return selected->index;
	}

private:
	std::vector<std::uint32_t> keys;
	unsigned capacity;
	bool allocateOnRead;
	std::size_t lastReplacement;
	std::unordered_map<std::uint32_t, std::size_t> owners;
};

}

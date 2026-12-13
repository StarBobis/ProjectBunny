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

	std::optional<std::size_t> Find(float id) const
	{
		std::uint32_t key = 0;
		std::memcpy(&key, &id, sizeof(key));
		const auto found = owners.find(key);
		if (found == owners.end())
			return {};
		return found->second;
	}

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
			if (selected->index >= keys.size()) {
				keys.resize(selected->index + 1, 0);
				occupied.resize(selected->index + 1, false);
			} else if (occupied[selected->index]) {
				owners.erase(keys[selected->index]);
			}
			keys[selected->index] = selected->key;
			occupied[selected->index] = true;
			owners.emplace(selected->key, selected->index);
		}
		return selected->index;
	}

	void EraseSlot(std::size_t slot)
	{
		if (slot < keys.size() && occupied[slot]) {
			owners.erase(keys[slot]);
			occupied[slot] = false;
		}
	}

	void Clear()
	{
		keys.clear();
		occupied.clear();
		owners.clear();
		lastReplacement = capacity ? static_cast<std::size_t>(capacity - 1) : 0;
	}

	bool AllocateOnRead() const { return allocateOnRead; }

private:
	std::vector<std::uint32_t> keys;
	std::vector<bool> occupied;
	unsigned capacity;
	bool allocateOnRead;
	std::size_t lastReplacement;
	std::unordered_map<std::uint32_t, std::size_t> owners;
};

}

#pragma once

#include <bit>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

// Only the tail is discoverable. Resident buffers keep their page alive, and
// each native resource also pins the heap for any outstanding COM references.
template<class Backend>
class DX12StaticIndexPages
{
	using Device = typename Backend::Device;
	struct Page {
		typename Backend::Owner owner;
		typename Backend::Heap heap;
		uint64_t next = 0;
	};

	std::mutex mutex;
	std::weak_ptr<Page> tail;
	uint64_t capacity = 0;
	uint64_t retired = 0;
	bool creating = false;

public:
	static constexpr uint64_t MaxAllocation = 256 * 1024;

	// Count candidate sections only. Never open a file or allocate a heap on reload.
	void Reset(unsigned candidates, uint64_t retiredGeneration)
	{
		std::lock_guard lock(mutex);
		retired = retiredGeneration;
		capacity = candidates < 2 ? 0 : candidates <= 4 ? 256 * 1024 :
			candidates <= 8 ? 512 * 1024 : candidates <= 16 ? 1024 * 1024 : 2048 * 1024;
		tail.reset();
	}

	typename Backend::Resource *Try(Device *device, const typename Backend::Desc &desc,
		uint64_t generation, std::shared_ptr<void> &keep, void *&mapped)
	{
		if (!device || !desc.Width || desc.Width > MaxAllocation)
			return nullptr;
		{
			std::lock_guard lock(mutex);
			if (!capacity || generation <= retired)
				return nullptr;
		}
		const auto info = Backend::Layout(device, desc);
		const uint64_t alignment = info.Alignment;
		if (!std::has_single_bit(alignment) || alignment > MaxAllocation ||
			info.SizeInBytes < desc.Width || info.SizeInBytes > MaxAllocation)
			return nullptr;
		const auto align = [alignment](uint64_t n) { return (n + alignment - 1) & ~(alignment - 1); };
		const uint64_t bytes = align(info.SizeInBytes);
		std::shared_ptr<Page> page;
		uint64_t offset = 0, newCapacity = 0;
		{
			std::lock_guard lock(mutex);
			if (generation <= retired || bytes >= capacity)
				return nullptr;
			page = tail.lock();
			if (page && page->owner.Get() == device && align(page->next) + bytes <= capacity) {
				offset = align(page->next);
				page->next = offset + bytes;
			} else {
				// Tiny patches may fill slack. Concurrent misses use the ordinary
				// upload path instead of waiting on a driver or opening duplicate heaps.
				if (desc.Width < 1024 || creating)
					return nullptr;
				creating = true;
				newCapacity = capacity;
			}
		}
		if (newCapacity) {
			// Never call the driver or drop a last COM reference under the lock.
			try {
				page = std::make_shared<Page>();
				page->owner = device;
				page->next = bytes;
				if (!Backend::Create(device, newCapacity, page->heap))
					page.reset();
			} catch (const std::bad_alloc &) {
				page.reset();
			}
			std::lock_guard lock(mutex);
			creating = false;
			if (!page || generation <= retired)
				return nullptr;
			tail = page;
		}
		// Never reuse a reservation, even after a placement or map failure.
		auto *resource = Backend::Place(device, page->heap, offset, desc, mapped);
		if (resource)
			keep = std::move(page);
		return resource;
	}
};

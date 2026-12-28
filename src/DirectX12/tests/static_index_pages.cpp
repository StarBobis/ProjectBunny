#include "../ModRuntime/DX12StaticIndexPages.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); } } while (false)

namespace {
struct Backend {
	using Device = int;
	struct Owner {
		Device *device = nullptr;
		void operator=(Device *d) { device = d; }
		Device *Get() const { return device; }
	};
	struct Desc { uint64_t Width, Alignment = 65536, SizeInBytes = 65536; };
	struct Heap { unsigned id; uint64_t capacity; };
	struct Resource { Heap heap; uint64_t offset; };
	static inline std::atomic<unsigned> creates = 0;
	static inline bool failCreate = false, failPlace = false;
	static inline void (*onCreate)() = nullptr;

	static Desc Layout(Device *, Desc desc) { return desc; }
	static bool Create(Device *, uint64_t bytes, Heap &heap)
	{
		if (onCreate)
			onCreate();
		heap = {++creates, bytes};
		return !failCreate;
	}
	static Resource *Place(Device *, Heap heap, uint64_t offset, Desc desc, void *&mapped)
	{
		CHECK(offset % desc.Alignment == 0 && offset + desc.SizeInBytes <= heap.capacity);
		if (failPlace)
			return nullptr;
		auto *buffer = new Resource{heap, offset};
		mapped = buffer;
		return buffer;
	}
};
DX12StaticIndexPages<Backend> pool;
int a, b;
struct Buffer {
	std::shared_ptr<void> page;
	std::unique_ptr<Backend::Resource> resource;
	bool Load(Backend::Desc desc, int *device = &a, uint64_t generation = 1)
	{
		void *mapped = nullptr;
		resource.reset(pool.Try(device, desc, generation, page, mapped));
		CHECK(mapped == resource.get());
		return resource != nullptr;
	}
};
}

int main()
{
	Buffer first, second;
	pool.Reset(1, 0);
	CHECK(!first.Load({2048}));
	pool.Reset(2, 0);
	for (auto desc : std::vector<Backend::Desc>{{0}, {366}, {262145}, {2048, 0}, {2048, 3},
			{2048, 65536, 2047}, {2048, 65536, UINT64_MAX}, {2048, 524288}, {262144, 65536, 262144}})
		CHECK(!first.Load(desc));
	CHECK(!Backend::creates);
	Backend::failCreate = true;
	CHECK(!first.Load({8192}) && !first.page);
	Backend::failCreate = false;
	CHECK(first.Load({8192}) && !first.resource->offset && first.resource->heap.capacity == 262144);
	Backend::failPlace = true;
	CHECK(!second.Load({2048}) && !second.page);
	Backend::failPlace = false;
	CHECK(second.Load({366}) && first.page == second.page && second.resource->offset == 131072);
	CHECK(second.Load({2048}, &b) && first.page != second.page);
	std::weak_ptr<void> old = first.page;
	pool.Reset(5, 1);
	CHECK(!old.expired() && !second.Load({2048}));
	CHECK(first.Load({2048}, &a, 2) && old.expired() && first.resource->heap.capacity == 524288);
	CHECK(second.Load({2048, 131072, 2048}, &a, 2) && second.resource->offset == 131072);
	CHECK(second.Load({2048}, &a, 2) && second.resource->offset == 262144);
	CHECK(second.Load({262144, 65536, 262144}, &a, 2) && first.page != second.page);
	// Simulate a reload and a racing allocation from inside the driver.
	pool.Reset(9, 2);
	Backend::onCreate = [] {
		Buffer racing;
		CHECK(!racing.Load({2048}, &a, 3));
		pool.Reset(17, 3);
	};
	CHECK(!second.Load({2048}, &a, 3));
	Backend::onCreate = nullptr;
	CHECK(!first.Load({256}, &a, 4));
	CHECK(first.Load({2048}, &a, 4) && first.resource->heap.capacity == 2097152);
	std::vector<Buffer> buffers(31);
	std::vector<std::thread> workers;
	for (size_t thread = 0; thread < 8; ++thread)
		workers.emplace_back([&, thread] {
			for (size_t i = thread; i < buffers.size(); i += 8)
				CHECK(buffers[i].Load({4096}, &a, 4));
		});
	for (auto &worker : workers)
		worker.join();
	std::set<uint64_t> offsets{0};
	for (auto &buffer : buffers)
		CHECK(buffer.page == first.page && offsets.insert(buffer.resource->offset).second);
	CHECK(second.Load({2048}, &a, 4) && first.page != second.page && second.resource->offset == 0);
	std::puts("PASS static index page budgets, failures, alignment, ownership, reload and concurrent reservations");
}

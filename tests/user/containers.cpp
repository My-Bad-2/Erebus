#include <containers/bplus_tree.hpp>
#include <containers/hashmap.hpp>
#include <cstddef>
#include <cstdint>

#include "ktest.hpp"
#include "rt/heap.hpp"
#include "rt/sync.hpp"

namespace user::testing {
namespace {
struct AllocStats {
  std::size_t live_bytes = 0;
  std::size_t allocs = 0;
  std::size_t frees = 0;
  std::size_t fail_after = ~std::size_t{0};
};

struct CountingAllocator {
  AllocStats* stats = nullptr;

  [[nodiscard]] void* allocate(std::size_t bytes, std::size_t alignment) noexcept {
    if (stats == nullptr || stats->allocs >= stats->fail_after) {
      return nullptr;
    }

    void* ptr = rt::heap::alloc_aligned(alignment, bytes);
    if (ptr != nullptr) {
      stats->live_bytes += bytes;
      ++stats->allocs;
    }
    return ptr;
  }

  void deallocate(void* ptr, std::size_t bytes, std::size_t) noexcept {
    if (ptr != nullptr && stats != nullptr) {
      stats->live_bytes -= bytes;
      ++stats->frees;
      rt::heap::free(ptr);
    }
  }
};
}  // namespace

KTEST(Containers, bplus_tree_works_in_userspace) {
  ulib::BPlusTree<std::uint64_t, std::uint64_t, 128, rt::heap::Allocator, rt::LockPolicy<rt::Mutex>>
      tree;
  for (std::uint64_t i = 0; i < 512; ++i) {
    KREQUIRE(tree.insert(i * 3, i + 10));
  }

  KEXPECT_EQ(tree.size(), 512u);
  std::uint64_t val = 0;
  KEXPECT(tree.get(30, val));
  KEXPECT_EQ(val, 20u);

  for (std::uint64_t i = 0; i < 512; i += 2) {
    KREQUIRE(tree.erase(i * 3));
  }

  KEXPECT_EQ(tree.size(), 256u);
  tree.clear();
  KEXPECT(tree.empty());
}

KTEST(Containers, bplus_tree_tracks_allocations_and_handles_oom) {
  AllocStats stats{};
  {
    ulib::BPlusTree<std::uint64_t, std::uint64_t, 128, CountingAllocator> tree{
        CountingAllocator{&stats}};
    for (std::uint64_t i = 0; i < 200; ++i) {
      KREQUIRE(tree.insert(i, i * 2));
    }

    // Fail the next allocation; existing keys remain readable and consistent.
    stats.fail_after = stats.allocs;
    bool saw_oom = false;
    std::uint64_t inserted = 200;
    for (std::uint64_t i = 200; i < 400; ++i) {
      if (!tree.insert(i, i * 2)) {
        saw_oom = true;
        break;
      }
      ++inserted;
    }

    KEXPECT(saw_oom);
    KEXPECT_EQ(tree.size(), inserted);
    for (std::uint64_t i = 0; i < inserted; ++i) {
      std::uint64_t val = 0;
      KREQUIRE(tree.get(i, val));
      KREQUIRE_EQ(val, i * 2);
    }
  }

  KEXPECT_EQ(stats.live_bytes, 0u);
  KEXPECT_EQ(stats.allocs, stats.frees);
}

KTEST(Containers, hashmap_works_in_userspace_with_custom_allocator) {
  AllocStats stats{};
  std::uint64_t values[128]{};
  {
    ulib::FastHashMap<std::uint64_t, std::uint64_t, 4, CountingAllocator, rt::LockPolicy<rt::Mutex>>
        map{CountingAllocator{&stats}};

    for (std::uint64_t i = 0; i < 128; ++i) {
      values[i] = i + 100;
      KREQUIRE(map.insert((i + 1) << 12, &values[i]));
    }

    KEXPECT_EQ(map.size(), 128u);
    KEXPECT_EQ(map.lookup(16ull << 12), &values[15]);
    KEXPECT_EQ(map.erase(16ull << 12), &values[15]);
    KEXPECT_EQ(map.lookup(16ull << 12), nullptr);
    KEXPECT_EQ(map.size(), 127u);
  }

  KEXPECT_EQ(stats.live_bytes, 0u);
  KEXPECT_EQ(stats.allocs, stats.frees);

  ulib::FastHashMap<std::uint64_t, std::uint64_t, 2> default_map;
  KREQUIRE(default_map.insert(0x1000u, &values[0]));
  KEXPECT_EQ(default_map.lookup(0x1000u), &values[0]);
}
}  // namespace user::testing
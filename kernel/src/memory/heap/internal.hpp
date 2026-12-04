#pragma once

#include <atomic>
#include <cstdint>

#include "memory/address.hpp"
#include "memory/heap.hpp"
#include "memory/pmm.hpp"

namespace kernel::memory::heap::detail {
inline constexpr std::uint16_t SLUB_NO_IDX = 0xFFFF;

inline constexpr std::uint32_t KMALLOC_MIN_SHIFT = 3;   // 2^3 = 8B
inline constexpr std::uint32_t KMALLOC_MAX_SHIFT = 15;  // 2^15 = 32KB
inline constexpr std::uint32_t NUM_KMALLOC_CACHES = KMALLOC_MAX_SHIFT - KMALLOC_MIN_SHIFT + 1;
inline constexpr std::size_t MIN_ALLOC_SIZE = std::size_t{1} << KMALLOC_MIN_SHIFT;

inline constexpr std::uint32_t MIN_OBJECTS_PER_SLAB = 32;
inline constexpr std::uint8_t MAX_SLAB_ORDER = 3;

static_assert((PAGE_SIZE << MAX_SLAB_ORDER) / sizeof(void*) <= 0x7FFF);

extern KmemCache* g_meta_cache;
extern KmemCache* g_meta_cpu_array;
extern KmemCache* g_meta_node_array;
extern KmemCache* g_kmalloc_caches[NUM_KMALLOC_CACHES];

extern utils::QSpinlock g_cache_list_lock;
extern std::atomic<KmemCache*> g_cache_list;

[[nodiscard]] inline char* page_to_virt(const pmm::Page* page) noexcept {
  return DirectMap::phys_to_virt(pmm::page_to_phys(page)).as<char>();
}

[[nodiscard]] inline pmm::Page* virt_to_page(const void* ptr) noexcept {
  if (const auto phys = DirectMap::virt_to_phys(VirtualAddress{ptr})) [[likely]] {
    return pmm::phys_to_page(*phys);
  }

  return nullptr;
}

[[nodiscard]] constexpr std::uint8_t slab_order_for(const std::uint64_t size) noexcept {
  std::uint8_t order = 0;
  while ((PAGE_SIZE << order) < size) {
    ++order;
  }

  while (order < MAX_SLAB_ORDER && (PAGE_SIZE << order) / size < MIN_OBJECTS_PER_SLAB) {
    ++order;
  }

  return order;
}

[[nodiscard]] inline bool mostly_empty(const SlabState& state) noexcept {
  return state.in_use <= state.total / 2;
}
}  // namespace kernel::memory::heap::detail

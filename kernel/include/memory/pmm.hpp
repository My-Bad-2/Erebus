#pragma once

#include <expected>
#include <span>

#include "address.hpp"
#include "boot/limine.h"
#include "core/errors.hpp"
#include "memory.hpp"
#include "pmm/router.hpp"
#include "utils/logger.hpp"

namespace kernel::memory::pmm {
using AllocResult = std::optional<PhysicalAddress>;

namespace detail {
extern Page* g_vmemmap_base;
extern std::uint64_t g_max_pfn;
}  // namespace detail

[[nodiscard, gnu::always_inline]] inline bool pfn_valid(const std::uint64_t pfn) noexcept {
  return pfn < detail::g_max_pfn;
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t page_to_pfn(const Page* page) noexcept {
  return static_cast<std::uint64_t>(page - detail::g_vmemmap_base);
}

[[nodiscard, gnu::always_inline]] inline Page* pfn_to_page(const std::uint64_t pfn) noexcept {
  if (!pfn_valid(pfn)) [[unlikely]] {
    utils::logger::fatal("PMM: pfn_to_page out of bounds (PFN: {}, MAX: {})\n", pfn,
                         detail::g_max_pfn);
  }

  return detail::g_vmemmap_base + pfn;
}

[[nodiscard, gnu::always_inline]] inline PhysicalAddress page_to_phys(const Page* pg) noexcept {
  return PhysicalAddress{page_to_pfn(pg) * PAGE_SIZE};
}

[[nodiscard, gnu::always_inline]] inline Page* phys_to_page(const PhysicalAddress phys) noexcept {
  return pfn_to_page(phys.value() / PAGE_SIZE);
}

[[nodiscard]] AllocResult alloc_pages(PageMobility mobility, std::uint8_t order = 0) noexcept;
[[nodiscard]] AllocResult alloc_pages_zeroed(PageMobility mobility,
                                             std::uint8_t order = 0) noexcept;
[[nodiscard]] AllocResult alloc_pages_on_node(std::uint32_t target_node, PageMobility mobility,
                                              std::uint8_t order = 0) noexcept;
std::size_t alloc_pages_bulk(PageMobility mobility, std::uint8_t order,
                             std::span<PhysicalAddress> out_buffer) noexcept;

// Freeing a block that has no references left is a fatal error (double free).
void free_pages(PhysicalAddress phys, std::uint8_t order = 0) noexcept;
void free_pages_bulk(std::span<const PhysicalAddress> addresses, std::uint8_t order = 0) noexcept;

// Requires: the calling thread can wait for other CPUs.
std::size_t drain_cpu_caches(std::uint32_t node_id) noexcept;

using Migrator = void (*)(std::span<const PhysicalAddress> frames, std::span<Error> results,
                          PhysicalAddress avoid_start, std::size_t avoid_bytes) noexcept;

inline constexpr std::size_t MIGRATION_BATCH = 32;
inline constexpr std::size_t MIGRATION_BATCH_BYTES = std::size_t{2} << 20;

void set_migrator(Migrator migrator) noexcept;

// Requires: no allocation larger than the block covers it: it holds a free block, or allocations of
// its own. The caller can sleep and is not in a read section.
[[nodiscard]] std::expected<void, Error> evacuate_block(PhysicalAddress block,
                                                        std::uint8_t order) noexcept;

// Requires: as for evacuate_block().
[[nodiscard]] bool compact(std::uint32_t node_id, std::uint8_t order) noexcept;

struct MemoryInfo {
  std::uint64_t total_pages{0};  // Usable RAM the PMM manages, free or not.
  std::uint64_t free_pages{0};

  [[nodiscard]] constexpr std::uint64_t total_bytes() const noexcept {
    return total_pages * PAGE_SIZE;
  }

  [[nodiscard]] constexpr std::uint64_t free_bytes() const noexcept {
    return free_pages * PAGE_SIZE;
  }

  [[nodiscard]] constexpr std::uint64_t used_pages() const noexcept {
    return free_pages < total_pages ? total_pages - free_pages : 0;
  }
};

[[nodiscard]] std::uint64_t total_pages() noexcept;
[[nodiscard]] inline std::uint64_t total_bytes() noexcept { return total_pages() * PAGE_SIZE; }
[[nodiscard]] std::uint32_t node_count() noexcept;
[[nodiscard]] MemoryInfo memory_info() noexcept;
[[nodiscard]] MemoryInfo node_memory_info(std::uint32_t node_id) noexcept;
void print_stats() noexcept;

void initialize(std::span<limine_memmap_entry*> memmap, std::uint32_t total_cpus) noexcept;
}  // namespace kernel::memory::pmm

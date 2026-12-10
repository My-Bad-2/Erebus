#pragma once

#include <atomic>
#include <cstdint>
#include <ring_buffer.hpp>
#include <span>

#include "free_area.hpp"
#include "memory/pmm/pcp_cache.hpp"
#include "utils/lock.hpp"

namespace kernel::memory::pmm {
struct ZoneWatermarks {
  std::uint64_t min;   // Emergency reserve.
  std::uint64_t low;   // Below this, reclaim is kicked.
  std::uint64_t high;  // Reclaim stops once the zone is back above this.
};

class NumaNode;

class alignas(std::hardware_destructive_interference_size) MobilityZone {
  friend NumaNode;
  friend class Router;

  mutable utils::QSpinlock m_lock;
  std::atomic<std::uint32_t> m_active_orders_bitmap{0};
  FreeArea m_areas[MAX_ORDER + 1];

  alignas(
      std::hardware_destructive_interference_size) std::atomic<std::uint64_t> m_total_free_pages{0};

  alignas(std::hardware_destructive_interference_size) PageMobility m_mobility;
  NumaNode* m_parent_node;
  ZoneWatermarks m_watermarks{};
  PcpCache* m_pcp_cache{nullptr};

  alignas(std::hardware_destructive_interference_size)
      klib::MpscRingBuffer<Page*, 512> m_deferred_frees;

  [[nodiscard]] Page* extract_block_internal(std::uint8_t requested_order) noexcept;
  void buddy_merge_internal(Page* page, std::uint8_t order) noexcept;

  void flush_deferred_frees_internal() noexcept;
  void evaluate_watermarks(std::uint64_t curr_free, std::uint8_t requested_order,
                           bool alloc_failed) const noexcept;

  [[nodiscard]] Page* alloc_pages_locked(std::uint8_t requested_order) noexcept;
  void free_page_locked(Page* page, std::uint8_t order) noexcept;

  [[nodiscard]] bool batch_refill_pcp(PcpList& list, std::uint8_t order) noexcept;
  void batch_drain_pcp(PcpList& list, std::uint8_t order) noexcept;

  [[nodiscard]] Page* adopt_stolen_block(Page* block, std::uint8_t block_order,
                                         std::uint8_t requested_order) noexcept;

 public:
  MobilityZone(NumaNode* parent, PageMobility mobility) noexcept
      : m_mobility{mobility}, m_parent_node{parent} {}

  MobilityZone(const MobilityZone&) = delete;
  MobilityZone& operator=(const MobilityZone&) = delete;

  [[nodiscard]] PageMobility get_mobility() const noexcept { return m_mobility; }
  [[nodiscard]] utils::QSpinlock& get_lock() noexcept { return m_lock; }
  [[nodiscard]] ZoneWatermarks get_watermarks() const noexcept { return m_watermarks; }

  [[nodiscard]] std::uint64_t get_free_pages() const noexcept {
    return m_total_free_pages.load(std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void add_free_pages(std::uint64_t count) noexcept {
    // All runtime writers hold m_lock; release the updated count with a plain relaxed store.
    m_total_free_pages.store(m_total_free_pages.load(std::memory_order_relaxed) + count,
                             std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void sub_free_pages(std::uint64_t count) noexcept {
    m_total_free_pages.store(m_total_free_pages.load(std::memory_order_relaxed) - count,
                             std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] bool is_order_active(std::uint8_t order) const noexcept {
    return (m_active_orders_bitmap.load(std::memory_order_relaxed) & (1u << order)) != 0;
  }

  [[gnu::always_inline]] void set_order_active(std::uint8_t order) noexcept {
    m_active_orders_bitmap.store(
        m_active_orders_bitmap.load(std::memory_order_relaxed) | (1u << order),
        std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void clear_order_active(std::uint8_t order) noexcept {
    m_active_orders_bitmap.store(
        m_active_orders_bitmap.load(std::memory_order_relaxed) & ~(1u << order),
        std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] std::uint32_t get_active_orders_bitmap() const noexcept {
    return m_active_orders_bitmap.load(std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] FreeArea& get_area(std::uint8_t order) noexcept {
    return m_areas[order];
  }

  [[nodiscard, gnu::always_inline]] const FreeArea& get_area(std::uint8_t order) const noexcept {
    return m_areas[order];
  }

  // Requires: the block's head descriptor was set up with PageState::Free and this zone's mobility.
  [[gnu::always_inline]] void inject_free_page_cold(Page* page, const std::uint8_t order) noexcept {
    m_areas[order].push_cold(page);
    set_order_active(order);
    add_free_pages(1ul << order);
  }

  void set_watermarks(const std::uint64_t total_present_pages) noexcept {
    m_watermarks.min = total_present_pages / 100;
    m_watermarks.low = (total_present_pages * 3) / 100;
    m_watermarks.high = (total_present_pages * 5) / 100;
  }

  void allocate_pcp(void* pcp_memory) noexcept { m_pcp_cache = static_cast<PcpCache*>(pcp_memory); }
  void tune_pcp(const std::uint32_t total_cpus) const noexcept {
    if (!m_pcp_cache) {
      return;
    }

    const std::uint64_t zone_pages = get_free_pages();

    for (std::uint32_t c = 0; c < total_cpus; ++c) {
      for (std::uint8_t order = 0; order <= PCP_MAX_ORDER; ++order) {
        m_pcp_cache[c].lists[order].tune(zone_pages >> order, order);
      }
    }
  }

  [[nodiscard]] Page* alloc_pages(std::uint8_t requested_order) noexcept;
  [[nodiscard]] std::size_t alloc_bulk(std::uint8_t requested_order, std::span<Page*> out) noexcept;
  void free_page(Page* page, std::uint8_t order) noexcept;
  void free_page_irq_disabled(Page* page, std::uint8_t order, std::uint32_t cpu,
                              std::uint32_t local_node) noexcept;

  // Requires: interrupts are off: the lists belong to the CPU, which uses them with interrupts off.
  std::uint64_t drain_pcp_local() noexcept;
  [[nodiscard]] Page* extract_largest_block_for_steal(std::uint8_t min_order) noexcept;
  [[nodiscard]] bool has_free_block(std::uint8_t order) const noexcept;
  [[nodiscard]] std::size_t compaction_candidates(std::uint8_t order,
                                                  std::span<std::uint64_t> out) const noexcept;
  [[nodiscard]] bool isolate(Page* head, std::uint8_t order) noexcept;

  // Requires: every frame in the block is the caller's, and no head inside it is PageState::Free.
  void release_isolated(Page* head, std::uint8_t order) noexcept;
  [[nodiscard]] std::uint32_t calculate_fragmentation_index() const noexcept;
};

inline std::atomic g_daemons_active{false};
}  // namespace kernel::memory::pmm

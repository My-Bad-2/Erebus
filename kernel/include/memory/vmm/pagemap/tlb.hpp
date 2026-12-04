#pragma once

#include <limits>

#include "hal/hal.hpp"
#include "pagemap.hpp"

namespace kernel::memory::vmm::tlb {
inline constexpr std::size_t FLUSH_ALL = std::numeric_limits<std::size_t>::max();

namespace detail {
struct PcidAccess;
}  // namespace detail

class PcidManager {
  friend struct detail::PcidAccess;

  struct Slot {
    std::uint64_t key;    // PageMap generation, or DEAD_KEY.
    std::uint32_t epoch;  // Slot is live only if this matches the current epoch.
    std::uint16_t pcid;
  };

  static constexpr std::size_t TABLE_SIZE = 8192;
  static constexpr std::size_t TABLE_MASK = TABLE_SIZE - 1;
  static constexpr std::uint16_t MAX_PCID = 4095;
  static constexpr std::uint64_t DEAD_KEY = 0;

  std::array<Slot, TABLE_SIZE> m_table{};
  std::uint32_t m_curr_epoch{1};
  std::uint16_t m_next_pcid{1};
  PageMap* m_active{nullptr};  // What load() put in CR3 last.

  void rollover_epoch() noexcept;
  [[nodiscard]] static constexpr std::size_t hash(const std::uint64_t key) noexcept {
    constexpr std::uint64_t GOLDEN_RATIO = 11400714819323198485ul;
    return (key * GOLDEN_RATIO) >> (64 - std::countr_zero(TABLE_SIZE));
  }

 public:
  PcidManager() noexcept = default;
  PcidManager(const PcidManager&) = delete;
  PcidManager& operator=(const PcidManager&) = delete;

  void load(PageMap* pagemap) noexcept;
  [[nodiscard]] PageMap* active() const noexcept { return m_active; }
  [[nodiscard]] std::uint16_t get_active_pcid(const PageMap* pagemap) const noexcept;
  void invalidate_active_pcid(const PageMap* pagemap) noexcept;
};

struct ShootdownRequest {
  const PageMap* pmap;
  VirtualAddress base_virt;
  std::size_t size_bytes;
  PageSize stride;
};

class ShootdownCoordinator {
 public:
  ShootdownCoordinator() noexcept = default;
  static void cpu_online() noexcept;
  static void broadcast(PageMap* pmap, VirtualAddress virt, std::size_t size_bytes,
                        PageSize stride = PageSize::Size4K) noexcept;
  static void local_invalidate(const PageMap* pmap, VirtualAddress virt, std::size_t size,
                               PageSize stride) noexcept;

  // Requires: the calling thread can wait for other CPUs.
  static void retire(PageMap* pmap) noexcept;
  static void queue_invlpgb(VirtualAddress virt, std::size_t size_bytes, std::uint16_t target_pcid,
                            PageSize stride, bool global = false) noexcept;
};
}  // namespace kernel::memory::vmm::tlb

#pragma once

#include <cstdint>
#include <span>

#include "hal/smp/cpu_info.hpp"

namespace kernel::sched {
class RunQueue;
class Thread;

inline constexpr std::uint32_t FULL_CAPACITY = 1024;
inline constexpr std::uint32_t SMALL_CORE_PERCENT = 60;
inline constexpr std::uint32_t UNKNOWN_MHZ = 1000;

[[nodiscard]] constexpr std::uint32_t core_performance(hw::CoreType type,
                                                       std::uint32_t max_mhz) noexcept {
  const std::uint32_t mhz = max_mhz != 0 ? max_mhz : UNKNOWN_MHZ;
  return mhz * (type == hw::CoreType::Atom ? SMALL_CORE_PERCENT : 100);
}

[[nodiscard]] constexpr std::uint32_t scale_capacity(const std::uint32_t performance,
                                                     const std::uint32_t fastest) noexcept {
  if (fastest == 0 || performance >= fastest) {
    return FULL_CAPACITY;
  }

  const std::uint64_t scaled = std::uint64_t{performance} * FULL_CAPACITY / fastest;
  return scaled != 0 ? static_cast<std::uint32_t>(scaled) : 1;
}

[[nodiscard]] constexpr bool is_less_busy(std::uint32_t load_a, std::uint32_t capacity_a,
                                          std::uint32_t load_b, std::uint32_t capacity_b) noexcept {
  return std::uint64_t{load_a + 1} * capacity_b < std::uint64_t{load_b + 1} * capacity_a;
}

struct SharingShifts {
  std::uint32_t core{0};     // Within a core: SMT threads.
  std::uint32_t cluster{0};  // Within what shares a mid-level cache, or a module.
  std::uint32_t cache{0};    // Within what shares the last-level cache.
  std::uint32_t package{0};  // Within a package.
};

[[nodiscard]] SharingShifts sharing_shifts(std::span<const hw::TopologyInfo> levels,
                                           std::span<const hw::CacheInfo> caches) noexcept;

[[nodiscard]] inline SharingShifts sharing_shifts(const hw::CpuInfo& info) noexcept {
  return sharing_shifts(info.topology(), info.caches());
}

namespace balance {
void build_domains() noexcept;

// Requires: every CPU that is coming up has, and none of them went through this yet.
void publish_capacities() noexcept;
[[nodiscard]] std::uint32_t select_cpu(const Thread& thread) noexcept;
void offer_spare_work(RunQueue& rq) noexcept;
[[nodiscard]] bool steal_work(RunQueue& rq) noexcept;
}  // namespace balance
}  // namespace kernel::sched

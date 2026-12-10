#pragma once

#include <atomic>
#include <bit>
#include <cstdint>
#include <maths.hpp>
#include <memory>
#include <new>

#include "hal/smp/smp.hpp"

namespace kernel::hw {
class ActivePcidTracker {
  std::uint32_t m_blocks{};
  std::unique_ptr<std::atomic<std::uint64_t>[]> m_mask;
  std::unique_ptr<std::atomic<std::uint16_t>[]> m_cpu_pcids;

 public:
  ActivePcidTracker() noexcept {
    const std::size_t total_cpus = smp::possible_cpus();
    m_blocks = klib::maths::div_round_up(total_cpus, 64u);
    m_mask.reset(new std::atomic<std::uint64_t>[m_blocks] {});
    m_cpu_pcids.reset(new std::atomic<std::uint16_t>[total_cpus] {});
  }

  ~ActivePcidTracker() noexcept = default;
  ActivePcidTracker(const ActivePcidTracker&) = delete;
  ActivePcidTracker& operator=(const ActivePcidTracker&) = delete;

  [[nodiscard]] bool valid() const noexcept { return m_mask && m_cpu_pcids; }

  void mark(const std::uint32_t cpu_id, const std::uint16_t pcid) noexcept {
    m_cpu_pcids[cpu_id].store(pcid, std::memory_order_relaxed);
    m_mask[cpu_id / 64].fetch_or(1ul << (cpu_id % 64), std::memory_order_release);
  }

  void unmark(const std::uint32_t cpu_id) noexcept {
    m_mask[cpu_id / 64].fetch_and(~(1ul << (cpu_id % 64)), std::memory_order_release);
  }

  [[nodiscard]] bool test(const std::uint32_t cpu_id) const noexcept {
    return (m_mask[cpu_id / 64].load(std::memory_order_acquire) & (1ul << (cpu_id % 64))) != 0;
  }

  [[nodiscard]] bool has_other_cpus(const std::uint32_t my_cpu) const noexcept {
    const std::uint32_t my_block = my_cpu / 64;
    const std::uint64_t self_bit = 1ul << (my_cpu % 64);

    for (std::uint32_t i = 0; i < m_blocks; ++i) {
      std::uint64_t block = m_mask[i].load(std::memory_order_acquire);
      if (i == my_block) {
        block &= ~self_bit;
      }

      if (block != 0) {
        return true;
      }
    }

    return false;
  }

  template <typename Func>
  void for_each_active_cpu(Func&& callback) const noexcept {
    for (std::uint32_t i = 0; i < m_blocks; ++i) {
      std::uint64_t block = m_mask[i].load(std::memory_order_acquire);

      while (block != 0) {
        const std::uint32_t bit = std::countr_zero(block);
        const std::uint32_t target_cpu = (i * 64) + bit;
        const std::uint16_t target_pcid = m_cpu_pcids[target_cpu].load(std::memory_order_relaxed);

        callback(target_cpu, target_pcid);
        block &= (block - 1);
      }
    }
  }
};
}  // namespace kernel::hw

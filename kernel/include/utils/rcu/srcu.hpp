#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "hal/smp/percpu.hpp"
#include "sched/mutex.hpp"

namespace kernel::utils::rcu {
class alignas(std::hardware_destructive_interference_size) SleepableDomain {
 public:
  constexpr SleepableDomain() noexcept = default;

  SleepableDomain(const SleepableDomain&) = delete ("SleepableDomain cannot be copied");
  SleepableDomain& operator=(const SleepableDomain&) = delete ("SleepableDomain cannot be copied");
  SleepableDomain(SleepableDomain&&) = delete ("SleepableDomain cannot be moved");
  SleepableDomain& operator=(SleepableDomain&&) = delete ("SleepableDomain cannot be moved");

  [[nodiscard]] bool initialize() noexcept;

  // Requires: nobody is in a read section of the domain, or in synchronize(), and nobody will be.
  void destroy() noexcept;

  [[nodiscard, gnu::always_inline]] std::uint32_t read_lock() noexcept {
    const std::uint32_t generation = m_generation.load(std::memory_order_relaxed) & 1u;
    counters().locks[generation].fetch_add(1, std::memory_order_seq_cst);
    return generation;
  }

  [[gnu::always_inline]] void read_unlock(const std::uint32_t token) noexcept {
    counters().unlocks[token & 1u].fetch_add(1, std::memory_order_seq_cst);
  }

  // Requires: the calling thread can sleep, and is not in a read section of this domain.
  void synchronize() noexcept;

  [[nodiscard]] bool has_readers(std::uint32_t generation) const noexcept;

 private:
  struct alignas(std::hardware_destructive_interference_size) Counters {
    std::array<std::atomic<std::uint64_t>, 2> locks{};
    std::array<std::atomic<std::uint64_t>, 2> unlocks{};
  };

  // Any CPU's counters are correct. The caller's keep the cache line local.
  [[nodiscard, gnu::always_inline]] Counters& counters() noexcept {
    Counters* per_cpu = m_per_cpu.load(std::memory_order_acquire);
    return per_cpu != nullptr ? per_cpu[hw::percpu::id()] : m_shared;
  }

  void wait_until_drained(std::uint32_t generation) const noexcept;

  std::atomic<Counters*> m_per_cpu{nullptr};
  std::uint32_t m_cpu_count{0};  // Entries in m_per_cpu.
  std::atomic<std::uint32_t> m_generation{0};
  sched::Mutex m_sync{};
  Counters m_shared{};  // Before initialize(), and for readers that started before it.
};

class [[nodiscard]] SleepableReadGuard {
  SleepableDomain& m_domain;
  std::uint32_t m_token;

 public:
  [[gnu::always_inline]] explicit SleepableReadGuard(SleepableDomain& domain) noexcept
      : m_domain(domain), m_token(domain.read_lock()) {}

  [[gnu::always_inline]] ~SleepableReadGuard() noexcept { m_domain.read_unlock(m_token); }

  SleepableReadGuard(const SleepableReadGuard&) = delete ("SleepableReadGuard cannot be copied");
  SleepableReadGuard& operator=(const SleepableReadGuard&) =
      delete ("SleepableReadGuard cannot be copied");
  SleepableReadGuard(SleepableReadGuard&&) = delete ("SleepableReadGuard cannot be moved");
  SleepableReadGuard& operator=(SleepableReadGuard&&) =
      delete ("SleepableReadGuard cannot be moved");

  static constexpr void is_rcu_read_guard_witness() noexcept {}
};
}  // namespace kernel::utils::rcu

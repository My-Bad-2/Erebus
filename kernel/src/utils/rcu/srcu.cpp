module;

#include <macros/assert.hpp>

module erebus.kernel;

import erebus.base;
import :base;
import std;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::utils::rcu {
namespace {
// Writer backoff between looks at an undrained generation: short at first for readers that don't
// sleep, longer for those that do.
constexpr klib::Duration FIRST_BACKOFF = klib::Duration::microseconds(20);
constexpr klib::Duration MAX_BACKOFF = klib::Duration::milliseconds(10);
}  // namespace

bool SleepableDomain::initialize() noexcept {
  if (m_per_cpu.load(std::memory_order_acquire) != nullptr) {
    return true;
  }

  m_sync.lock();
  if (m_per_cpu.load(std::memory_order_relaxed) != nullptr) {
    m_sync.unlock();
    return true;
  }

  std::uint32_t cpus = hw::smp::possible_cpus();
  auto* per_cpu = new Counters[cpus];

  if (per_cpu == nullptr) [[unlikely]] {
    m_sync.unlock();
    return false;
  }

  m_cpu_count = cpus;
  m_per_cpu.store(per_cpu, std::memory_order_release);
  m_sync.unlock();
  return true;
}

void SleepableDomain::destroy() noexcept {
  if (const Counters* per_cpu = m_per_cpu.exchange(nullptr, std::memory_order_acq_rel)) {
    delete[] per_cpu;
  }

  m_cpu_count = 0;
}

bool SleepableDomain::has_readers(std::uint32_t generation) const noexcept {
  std::uint32_t g = generation & 1u;
  const Counters* per_cpu = m_per_cpu.load(std::memory_order_acquire);
  std::uint32_t cpus = per_cpu != nullptr ? m_cpu_count : 0;

  // Every unlock before any lock, with a full fence in between. See docs/synchronization.md.
  std::uint64_t unlocks = m_shared.unlocks[g].load(std::memory_order_acquire);
  for (std::uint32_t cpu = 0; cpu < cpus; ++cpu) {
    unlocks += per_cpu[cpu].unlocks[g].load(std::memory_order_acquire);
  }

  std::atomic_thread_fence(std::memory_order_seq_cst);

  std::uint64_t locks = m_shared.locks[g].load(std::memory_order_acquire);
  for (std::uint32_t cpu = 0; cpu < cpus; ++cpu) {
    locks += per_cpu[cpu].locks[g].load(std::memory_order_acquire);
  }

  return locks != unlocks;
}

void SleepableDomain::wait_until_drained(std::uint32_t generation) const noexcept {
  klib::Duration backoff = FIRST_BACKOFF;
  while (has_readers(generation)) {
    (void)sched::sleep_for(backoff);
    backoff = std::min(backoff * 2, MAX_BACKOFF);
  }
}

void SleepableDomain::synchronize() noexcept {
  KASSERT(hw::percpu::can_sleep());
  m_sync.lock();

  // Whatever the caller unlinked is visible to every reader that starts from here on.
  std::atomic_thread_fence(std::memory_order_seq_cst);

  // Readers that read the generation just before the last flip may have counted themselves in
  // after it, in the one that is not current. They go first.
  std::uint32_t current = m_generation.load(std::memory_order_relaxed) & 1u;
  wait_until_drained(current ^ 1u);

  m_generation.store(current ^ 1u, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_seq_cst);

  // New readers count in the other one now, so this one only drains.
  wait_until_drained(current);
  std::atomic_thread_fence(std::memory_order_seq_cst);

  m_sync.unlock();
}
}  // namespace kernel::utils::rcu

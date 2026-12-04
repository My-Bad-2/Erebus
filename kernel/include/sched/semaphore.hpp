#pragma once

#include <atomic>
#include <chrono.hpp>
#include <cstddef>

#include "sched/wait_queue.hpp"
#include "utils/assert.hpp"

namespace kernel::sched {
class Semaphore {
  std::atomic<std::ptrdiff_t> m_count;
  WaitQueue m_waiters{};

  void pass_on() noexcept;

 public:
  explicit Semaphore(const std::ptrdiff_t initial = 0) noexcept : m_count(initial) {
    KASSERT(initial >= 0);
  }

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void acquire() noexcept;
  [[nodiscard]] bool try_acquire() noexcept;

  // Requires: as for acquire().
  [[nodiscard]] bool try_acquire_for(klib::Duration timeout) noexcept;
  void release(std::ptrdiff_t count = 1) noexcept;
  [[nodiscard]] std::ptrdiff_t available() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::sched

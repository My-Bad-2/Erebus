#pragma once

#include <atomic>
#include <chrono.hpp>
#include <cstddef>

#include "sched/wait_queue.hpp"
#include "utils/assert.hpp"

namespace kernel::sched {
class Completion {
  std::atomic<bool> m_done{false};
  WaitQueue m_waiters{};

  void settle() noexcept { m_waiters.synchronize(); }

 public:
  constexpr Completion() noexcept = default;

  Completion(const Completion&) = delete;
  Completion& operator=(const Completion&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void wait() noexcept {
    m_waiters.wait([this] { return m_done.load(std::memory_order_acquire); });
    settle();
  }

  [[nodiscard]] bool wait_for(klib::Duration timeout) noexcept {
    const bool done =
        m_waiters.wait_for(timeout, [this] { return m_done.load(std::memory_order_acquire); });

    if (done) {
      settle();
    }

    return done;
  }

  void complete_all() noexcept {
    (void)m_waiters.wake_all_after([this] { m_done.store(true, std::memory_order_release); });
  }

  [[nodiscard]] bool is_done() const noexcept { return m_done.load(std::memory_order_acquire); }

  // Requires: nothing is waiting or about to complete it.
  void reset() noexcept { m_done.store(false, std::memory_order_relaxed); }
};

class Latch {
  std::atomic<std::ptrdiff_t> m_left;
  Completion m_done{};

 public:
  explicit Latch(const std::ptrdiff_t count) noexcept : m_left(count) {
    KASSERT(count >= 0);
    if (count == 0) {
      m_done.complete_all();
    }
  }

  Latch(const Latch&) = delete;
  Latch& operator=(const Latch&) = delete;

  void count_down(const std::ptrdiff_t count = 1) noexcept {
    KASSERT(count > 0);
    const std::ptrdiff_t prev = m_left.fetch_sub(count, std::memory_order_acq_rel);
    KASSERT(count <= prev);
    if (prev == count) {
      m_done.complete_all();
    }
  }

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void wait() noexcept { m_done.wait(); }
  [[nodiscard]] bool wait_for(const klib::Duration timeout) noexcept {
    return m_done.wait_for(timeout);
  }

  [[nodiscard]] bool is_done() const noexcept { return m_done.is_done(); }
};
}  // namespace kernel::sched

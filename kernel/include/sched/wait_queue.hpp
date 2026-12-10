#pragma once

#include <atomic>
#include <chrono.hpp>
#include <concepts>
#include <cstdint>
#include <limits>
#include <utility>

#include "drivers/clock.hpp"
#include "sched/scheduler.hpp"
#include "sched/sleep.hpp"
#include "utils/lock.hpp"

namespace kernel::sched {
class WaitQueue {
 public:
  class Waiter {
    friend class WaitQueue;

    Waiter* m_prev{nullptr};
    Waiter* m_next{nullptr};
    Thread* m_thread{current()};
    std::atomic<bool> m_queued{false};

   public:
    Waiter() noexcept = default;

    Waiter(const Waiter&) = delete;
    Waiter& operator=(const Waiter&) = delete;

    [[nodiscard]] bool is_queued() const noexcept {
      return m_queued.load(std::memory_order_acquire);
    }
  };

 private:
  utils::QSpinlock m_lock{};
  std::atomic<std::uint32_t> m_count{0};
  Waiter* m_head{nullptr};
  Waiter* m_tail{nullptr};

  void link_locked(Waiter& waiter) noexcept;
  void unlink_locked(const Waiter& waiter) noexcept;
  std::uint32_t collect_locked(WakeList& wakes, std::uint32_t max) noexcept;

 public:
  static constexpr std::uint32_t ALL = std::numeric_limits<std::uint32_t>::max();

  constexpr WaitQueue() noexcept = default;
  WaitQueue(const WaitQueue&) = delete;
  WaitQueue& operator=(const WaitQueue&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  template <std::predicate Pred>
  void wait(Pred&& pred) noexcept {
    if (pred()) {
      return;
    }

    Waiter waiter;
    while (true) {
      prepare(waiter);
      if (pred()) {
        break;
      }

      Scheduler::schedule();

      // The usual way back here: a wake, for a condition that holds. This is what saves it from
      // going back in line, through the lock, only to leave again.
      if (!waiter.is_queued() && pred()) {
        break;
      }
    }

    (void)finish(waiter);
  }

  template <std::predicate Pred>
  [[nodiscard]] bool wait_until(const klib::TimePoint deadline, Pred&& pred) noexcept {
    if (pred()) {
      return true;
    }

    const Alarm alarm{deadline};
    Waiter waiter;

    while (true) {
      prepare(waiter);
      if (pred()) {
        (void)finish(waiter);
        return true;
      }

      if (alarm.rang()) {
        (void)finish(waiter);
        return pred();
      }

      Scheduler::schedule();

      if (!waiter.is_queued() && pred()) {
        (void)finish(waiter);
        return true;
      }
    }
  }

  template <std::predicate Pred>
  [[nodiscard]] bool wait_for(const klib::Duration timeout, Pred&& pred) noexcept {
    return wait_until(drivers::SystemClock::now().saturating_add(timeout),
                      std::forward<Pred>(pred));
  }

  // Requires: the calling thread owns waiter, and can sleep.
  void prepare(Waiter& waiter) noexcept;

  bool finish(Waiter& waiter) noexcept;

  std::uint32_t wake(std::uint32_t count) noexcept;
  // Same as wake(), when the caller already issued a seq_cst RMW/fence after updating state.
  std::uint32_t wake_ordered(std::uint32_t count) noexcept;

  std::uint32_t wake_one() noexcept { return wake(1); }
  std::uint32_t wake_one_ordered() noexcept { return wake_ordered(1); }
  std::uint32_t wake_all() noexcept { return wake(ALL); }

  template <std::invocable Update>
  std::uint32_t wake_all_after(Update&& update) noexcept {
    WakeList wakes;
    std::uint32_t woken;

    hw::percpu::preempt_disable();
    {
      utils::IrqSaveGuard guard{m_lock};
      update();
      woken = collect_locked(wakes, ALL);
    }

    wakes.wake_all();
    hw::percpu::preempt_enable();
    return woken;
  }

  void synchronize() noexcept { utils::IrqSaveGuard guard{m_lock}; }

  [[nodiscard]] std::uint32_t waiters() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::sched

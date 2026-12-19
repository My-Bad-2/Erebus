#pragma once

#include <cstdint>
#include <time/chrono.hpp>

#include "sched/mutex.hpp"
#include "sched/wait_queue.hpp"

namespace kernel::sched {
class CondVar {
  WaitQueue m_waiters{};

  bool wait_locked(Mutex& mutex, const klib::TimePoint* deadline) noexcept;

 public:
  constexpr CondVar() noexcept = default;

  CondVar(const CondVar&) = delete;
  CondVar& operator=(const CondVar&) = delete;

  // Requires: the calling thread holds mutex and can otherwise sleep.
  void wait(Mutex& mutex) noexcept;
  [[nodiscard]] bool wait_for(Mutex& mutex, klib::Duration timeout) noexcept;
  [[nodiscard]] bool wait_until(Mutex& mutex, klib::TimePoint deadline) noexcept;

  void notify_one() noexcept { (void)m_waiters.wake_one(); }
  void notify_all() noexcept { (void)m_waiters.wake_all(); }
  [[nodiscard]] std::uint32_t waiters() const noexcept { return m_waiters.waiters(); }
};
}  // namespace kernel::sched

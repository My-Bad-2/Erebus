#pragma once

#include <atomic>
#include <chrono.hpp>

#include "hal/timer/timer.hpp"

namespace kernel::sched {
class Thread;

class Alarm {
  hw::timer::Timer m_timer{};
  Thread* m_thread{nullptr};
  std::atomic<bool> m_rang{false};

  static hw::timer::TimerAction ring(hw::timer::Timer& timer, void* alarm) noexcept;

 public:
  Alarm() noexcept = default;
  explicit Alarm(const klib::TimePoint deadline, const klib::Duration slack = {}) noexcept {
    set(deadline, slack);
  }

  Alarm(const Alarm&) = delete;
  Alarm& operator=(const Alarm&) = delete;
  ~Alarm() noexcept { m_timer.cancel_sync(); }

  // Requires: it was not set before.
  void set(klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  [[nodiscard]] bool rang() const noexcept { return m_rang.load(std::memory_order_acquire); }
};

// Whether an exit request ends a user thread's sleep early. System calls ask for that; the
// kernel's own back-offs, which user threads run too, must not be cut short.
enum class SleepMode : bool { Plain, Killable };

// False if the sleep was cut short. Requires: the thread can sleep (hw::percpu::can_sleep()).
bool sleep_until(klib::TimePoint deadline, klib::Duration slack = {},
                 SleepMode mode = SleepMode::Plain) noexcept;
bool sleep_for(klib::Duration duration, klib::Duration slack = {},
               SleepMode mode = SleepMode::Plain) noexcept;

// Requires: thread is not gone yet.
void cancel_sleep(Thread* thread) noexcept;
}  // namespace kernel::sched

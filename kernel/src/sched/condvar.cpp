module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :pagemap_detail;
import :percpu;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;

namespace kernel::sched {
bool CondVar::wait_locked(Mutex& mutex, const klib::TimePoint* deadline) noexcept {
  Alarm alarm;
  if (deadline != nullptr) {
    alarm.set(*deadline);
  }

  WaitQueue::Waiter waiter;
  m_waiters.prepare(waiter);

  // It is on the queue now, so a notification finds it, however this goes. Unlocking cannot block,
  // and if it gets preempted, the loop sees to it.
  mutex.unlock();

  while (true) {
    Scheduler::prepare_to_block();
    if (!waiter.is_queued() || alarm.rang()) {
      break;
    }

    Scheduler::schedule();
  }

  bool notified = m_waiters.finish(waiter);
  mutex.lock();
  return notified;
}

void CondVar::wait(Mutex& mutex) noexcept { (void)wait_locked(mutex, nullptr); }

bool CondVar::wait_for(Mutex& mutex, klib::Duration timeout) noexcept {
  return wait_until(mutex, drivers::SystemClock::now().saturating_add(timeout));
}

bool CondVar::wait_until(Mutex& mutex, klib::TimePoint deadline) noexcept {
  return wait_locked(mutex, &deadline);
}
}  // namespace kernel::sched

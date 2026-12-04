#include "sched/semaphore.hpp"

#include <algorithm>

#include "utils/assert.hpp"

namespace kernel::sched {
bool Semaphore::try_acquire() noexcept {
  std::ptrdiff_t count = m_count.load(std::memory_order_relaxed);

  while (count > 0) {
    if (m_count.compare_exchange_weak(count, count - 1, std::memory_order_acquire,
                                      std::memory_order_relaxed)) {
      return true;
    }
  }

  return false;
}

// A woken thread may leave with another token or time out, leaving tokens next to sleepers, so
// whoever leaves the line looks around first.
void Semaphore::pass_on() noexcept {
  if (m_count.load(std::memory_order_acquire) > 0) {
    (void)m_waiters.wake_one();
  }
}

void Semaphore::acquire() noexcept {
  if (try_acquire()) {
    return;
  }

  m_waiters.wait([this] { return try_acquire(); });
  pass_on();
}

bool Semaphore::try_acquire_for(const klib::Duration timeout) noexcept {
  if (try_acquire()) {
    return true;
  }

  const bool acquired = m_waiters.wait_for(timeout, [this] { return try_acquire(); });
  pass_on();
  return acquired;
}

void Semaphore::release(const std::ptrdiff_t count) noexcept {
  KASSERT(count > 0);

  m_count.fetch_add(count, std::memory_order_release);
  const auto wakes = static_cast<std::uint32_t>(std::min<std::ptrdiff_t>(count, WaitQueue::ALL));
  (void)m_waiters.wake(wakes);
}
}  // namespace kernel::sched

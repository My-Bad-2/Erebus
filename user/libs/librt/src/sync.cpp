#include "rt/sync.hpp"

#include <atomic>
#include <cstdint>

#include "sys/abi.hpp"
#include "sys/syscalls.hpp"
#include "tls.hpp"

namespace user::rt {
namespace detail {
struct Waiter {
  Waiter* next{nullptr};
  sys::CapId bell{sys::NULL_CAP};
  std::atomic<bool> woken{false};
};

namespace {
constexpr std::uint32_t MAX_SPINS = 64;

void push_waiter(Waiter*& head, Waiter*& tail, Waiter& waiter) noexcept {
  waiter.next = nullptr;
  if (tail != nullptr) {
    tail->next = &waiter;
  } else {
    head = &waiter;
  }

  tail = &waiter;
}

[[nodiscard]] Waiter* pop_waiter(Waiter*& head, Waiter*& tail) noexcept {
  Waiter* first = head;
  if (first == nullptr) {
    return nullptr;
  }

  head = first->next;
  if (head == nullptr) {
    tail = nullptr;
  }

  first->next = nullptr;
  return first;
}

void park_until_woken(Waiter& waiter) noexcept {
  while (!waiter.woken.load(std::memory_order_acquire)) {
    if (!waiter.bell.is_null()) [[likely]] {
      (void)sys::ipc::wait(waiter.bell);
    } else {
      sys::thread::yield();
    }
  }
}

void wake_waiter(Waiter* waiter) noexcept {
  // Copy the capability before setting woken: once woken is true, the waiter may return and destroy
  // its stack-allocated Waiter node.
  const sys::CapId bell = waiter->bell;
  waiter->woken.store(true, std::memory_order_release);
  if (!bell.is_null()) [[likely]] {
    (void)sys::ipc::signal(bell);
  }
}
}  // namespace
}  // namespace detail

void SpinLock::lock_slow() noexcept {
  std::uint32_t backoff = 1;
  while (true) {
    if (!m_locked.load(std::memory_order_relaxed) &&
        !m_locked.exchange(true, std::memory_order_acquire)) [[likely]] {
      return;
    }

    if (backoff < detail::MAX_SPINS) {
      for (std::uint32_t i = 0; i < backoff; ++i) {
        asm volatile("pause");
      }
      backoff <<= 1;
    } else {
      for (std::uint32_t i = 0; i < detail::MAX_SPINS; ++i) {
        if (!m_locked.load(std::memory_order_relaxed)) {
          break;
        }
        asm volatile("pause");
      }
      if (m_locked.load(std::memory_order_relaxed)) {
        sys::thread::yield();
      }
    }
  }
}

void Mutex::lock_slow() noexcept {
  for (std::uint32_t i = 0; i < detail::MAX_SPINS; ++i) {
    const std::uint32_t state = m_state.load(std::memory_order_relaxed);
    if ((state & CONTENDED) != 0) {
      break;
    }
    if ((state & LOCKED) == 0 && try_lock()) {
      return;
    }

    asm volatile("pause");
  }

  detail::Waiter waiter{};
  waiter.bell = tls::park_notification();

  m_queue_lock.lock();

  std::uint32_t state = m_state.load(std::memory_order_relaxed);
  while (true) {
    if ((state & LOCKED) == 0) {
      const std::uint32_t next = LOCKED | (m_head != nullptr ? CONTENDED : 0);
      if (m_state.compare_exchange_weak(state, next, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        m_queue_lock.unlock();
        return;
      }

      continue;
    }

    if ((state & CONTENDED) != 0) {
      break;
    }

    if (m_state.compare_exchange_weak(state, state | CONTENDED, std::memory_order_relaxed)) {
      break;
    }
  }

  detail::push_waiter(m_head, m_tail, waiter);
  m_queue_lock.unlock();

  // Ownership is handed off directly by unlock_slow() when waiter.woken becomes true.
  detail::park_until_woken(waiter);
}

void Mutex::unlock_slow() noexcept {
  m_queue_lock.lock();

  detail::Waiter* next = detail::pop_waiter(m_head, m_tail);
  if (next == nullptr) {
    m_state.store(0, std::memory_order_release);
    m_queue_lock.unlock();
    return;
  }

  // Keep LOCKED set (direct handoff to next) and update CONTENDED for any remaining waiters.
  m_state.store(LOCKED | (m_head != nullptr ? CONTENDED : 0), std::memory_order_release);
  m_queue_lock.unlock();

  detail::wake_waiter(next);
}

void CondVar::wait(Mutex& mutex) noexcept {
  detail::Waiter waiter{};
  waiter.bell = tls::park_notification();

  m_lock.lock();
  detail::push_waiter(m_head, m_tail, waiter);
  m_lock.unlock();

  mutex.unlock();
  detail::park_until_woken(waiter);
  mutex.lock();
}

void CondVar::notify_one() noexcept {
  m_lock.lock();
  detail::Waiter* next = detail::pop_waiter(m_head, m_tail);
  m_lock.unlock();

  if (next != nullptr) {
    detail::wake_waiter(next);
  }
}

void CondVar::notify_all() noexcept {
  m_lock.lock();
  detail::Waiter* list = m_head;
  m_head = nullptr;
  m_tail = nullptr;
  m_lock.unlock();

  while (list != nullptr) {
    detail::Waiter* next = list->next;
    detail::wake_waiter(list);
    list = next;
  }
}

void Semaphore::acquire_slow() noexcept {
  LockGuard guard{m_mutex};
  m_state.fetch_add(WAITER_ONE, std::memory_order_seq_cst);
  while (!try_acquire()) {
    m_cv.wait(m_mutex);
  }
  m_state.fetch_sub(WAITER_ONE, std::memory_order_relaxed);
}

void Semaphore::release_wake(std::uint32_t count) noexcept {
  LockGuard guard{m_mutex};
  if (count == 1) {
    m_cv.notify_one();
  } else {
    m_cv.notify_all();
  }
}
}  // namespace user::rt
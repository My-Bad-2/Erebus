export module erebus.rt:sync;

import std;
export import erebus.base;
export import erebus.containers;
export import erebus.sys;

export namespace user::rt {
namespace detail {
struct Waiter;
}  // namespace detail

class SpinLock {
  std::atomic<bool> m_locked{false};

  [[gnu::cold]] void lock_slow() noexcept;

 public:
  constexpr SpinLock() noexcept = default;
  SpinLock(const SpinLock&) = delete;
  SpinLock& operator=(const SpinLock&) = delete;

  void lock() noexcept {
    if (!m_locked.load(std::memory_order_relaxed) &&
        !m_locked.exchange(true, std::memory_order_acquire)) [[likely]] {
      return;
    }

    lock_slow();
  }
  [[nodiscard]] bool try_lock() noexcept {
    return !m_locked.load(std::memory_order_relaxed) &&
           !m_locked.exchange(true, std::memory_order_acquire);
  }
  void unlock() noexcept { m_locked.store(false, std::memory_order_release); }
};

class Mutex {
  static constexpr std::uint32_t LOCKED = 1u << 0;
  static constexpr std::uint32_t CONTENDED = 1u << 1;

  std::atomic<std::uint32_t> m_state{0};
  SpinLock m_queue_lock{};
  detail::Waiter* m_head{nullptr};
  detail::Waiter* m_tail{nullptr};

  void lock_slow() noexcept;
  void unlock_slow() noexcept;

 public:
  constexpr Mutex() noexcept = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  void lock() noexcept {
    std::uint32_t expected = 0;
    if (m_state.compare_exchange_strong(expected, LOCKED, std::memory_order_acquire,
                                        std::memory_order_relaxed)) [[likely]] {
      return;
    }

    lock_slow();
  }

  [[nodiscard]] bool try_lock() noexcept {
    std::uint32_t expected = 0;
    return m_state.compare_exchange_strong(expected, LOCKED, std::memory_order_acquire,
                                           std::memory_order_relaxed);
  }

  void unlock() noexcept {
    std::uint32_t expected = LOCKED;
    if (m_state.compare_exchange_strong(expected, 0, std::memory_order_release,
                                        std::memory_order_relaxed)) [[likely]] {
      return;
    }

    unlock_slow();
  }
};

template <typename Lock>
class LockGuard {
  Lock& m_lock;

 public:
  explicit LockGuard(Lock& lock) noexcept : m_lock(lock) { m_lock.lock(); }
  ~LockGuard() noexcept { m_lock.unlock(); }

  LockGuard(const LockGuard&) = delete;
  LockGuard& operator=(const LockGuard&) = delete;
};

class CondVar {
  SpinLock m_lock{};
  detail::Waiter* m_head{nullptr};
  detail::Waiter* m_tail{nullptr};

 public:
  constexpr CondVar() noexcept = default;
  CondVar(const CondVar&) = delete;
  CondVar& operator=(const CondVar&) = delete;

  void wait(Mutex& mutex) noexcept;

  template <typename Predicate>
  void wait(Mutex& mutex, Predicate&& pred) noexcept {
    while (!pred()) {
      wait(mutex);
    }
  }

  void notify_one() noexcept;
  void notify_all() noexcept;
};

class Semaphore {
  static constexpr std::uint64_t COUNT_MASK = 0xFFFF'FFFFull;
  static constexpr std::uint64_t WAITER_ONE = std::uint64_t{1} << 32;

  std::atomic<std::uint64_t> m_state;
  Mutex m_mutex{};
  CondVar m_cv{};

  void acquire_slow() noexcept;
  void release_wake(std::uint32_t count) noexcept;

 public:
  constexpr explicit Semaphore(std::uint32_t initial = 0) noexcept : m_state(initial) {}
  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  void acquire() noexcept {
    if (try_acquire()) [[likely]] {
      return;
    }
    acquire_slow();
  }

  [[nodiscard]] bool try_acquire() noexcept {
    std::uint64_t cur = m_state.load(std::memory_order_relaxed);
    while ((cur & COUNT_MASK) != 0) {
      if (m_state.compare_exchange_weak(cur, cur - 1, std::memory_order_acquire,
                                        std::memory_order_relaxed)) [[likely]] {
        return true;
      }
      asm volatile("pause");
    }
    return false;
  }

  void release(std::uint32_t count = 1) noexcept {
    if (count == 0) [[unlikely]] {
      return;
    }

    std::uint64_t prev = m_state.fetch_add(count, std::memory_order_seq_cst);
    if ((prev >> 32) != 0) [[unlikely]] {
      release_wake(count);
    }
  }
};

template <typename Lock = Mutex>
struct LockPolicy {
  Lock lock{};

  struct ReadGuard : LockGuard<Lock> {
    [[gnu::always_inline]] explicit ReadGuard(LockPolicy& p) noexcept : LockGuard<Lock>(p.lock) {}
  };

  using WriteGuard = ReadGuard;
};

static_assert(ulib::RwLockPolicy<LockPolicy<Mutex>>);
}  // namespace user::rt
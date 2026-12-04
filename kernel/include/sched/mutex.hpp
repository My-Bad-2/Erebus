#pragma once

#include <atomic>
#include <chrono.hpp>
#include <cstdint>

#include "hal/smp/percpu.hpp"
#include "sched/priority.hpp"
#include "sched/thread.hpp"
#include "utils/avl_tree.hpp"
#include "utils/linked_list.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::sched {
struct MutexWaiter : utils::AvlNode {
  MutexWaiter(Thread* owner, Mutex* wanted, const bool can_give_up) noexcept
      : thread(owner), mutex(wanted), has_time_limit(can_give_up) {}

  Thread* thread;
  Mutex* mutex;
  bool has_time_limit;  // It leaves by itself sooner or later, whatever else happens.
  bool granted{false};  // The last owner gave it the lock, see docs/synchronization.md.
  Priority priority{};  // The order in line. Changes only while out of the tree.
};

class Mutex : public utils::SListNode<Mutex, HeldMutexTag> {
  static constexpr std::uintptr_t WAITERS = 1u << 0;  // Unlocking has to look at the line.
  static constexpr std::uintptr_t HANDOFF = 1u << 1;  // The next owner is the first in line.
  static constexpr std::uintptr_t FLAGS = WAITERS | HANDOFF;

  struct Order {
    [[nodiscard]] static bool less(const MutexWaiter& a, const MutexWaiter& b) noexcept {
      return a.priority > b.priority;
    }

    static void update(MutexWaiter&) noexcept {}
  };

  using Line = utils::AvlTree<MutexWaiter, Order>;

  std::atomic<std::uintptr_t> m_state{0};

  // Where the owner took the lock, for whoever is deciding whether to wait for it. All this is good
  // for is telling that the owner is running, and it is out of date at worst: see spin_on_owner().
  std::atomic<std::uint32_t> m_owner_cpu{0};

  utils::QSpinlock m_wait_lock{};
  Line m_line{};
  Priority m_donation{};  // What it lends its owner, while it is on the owner's list.

  [[nodiscard]] static Thread* owner_of(const std::uintptr_t state) noexcept {
    return reinterpret_cast<Thread*>(state & ~FLAGS);
  }

  [[nodiscard]] static std::uintptr_t word_of(const Thread* thread) noexcept {
    return reinterpret_cast<std::uintptr_t>(thread);
  }

  void note_owner_cpu() noexcept { m_owner_cpu.store(hw::percpu::id(), std::memory_order_relaxed); }

  [[nodiscard]] bool spin_on_owner() noexcept;
  bool lock_slow(const klib::TimePoint* deadline) noexcept;
  void unlock_slow() noexcept;

  [[nodiscard]] bool try_take_locked(MutexWaiter& waiter) noexcept;
  void settle_owner_locked(MutexWaiter& waiter) noexcept;
  [[nodiscard]] bool stand_in_line_locked(MutexWaiter& waiter) noexcept;
  void leave_line_locked(MutexWaiter& waiter) noexcept;
  void clear_flags() noexcept;

  static bool refresh_priority(Thread& thread) noexcept;
  static void propagate(Mutex* mutex, const Thread* deadlock_on) noexcept;

  template <typename Retain>
  [[nodiscard]] static Mutex* next_in_chain(Thread* owner, const Thread*& deadlock_on,
                                            Retain&& retain) noexcept;

 public:
  constexpr Mutex() noexcept = default;

  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  // Requires: the calling thread can sleep (see hw::percpu::can_sleep()) and does not hold the
  // lock.
  void lock() noexcept {
    std::uintptr_t expected = 0;
    if (m_state.compare_exchange_strong(expected, word_of(hw::percpu::current_thread()),
                                        std::memory_order_acquire, std::memory_order_relaxed))
        [[likely]] {
      note_owner_cpu();
      return;
    }

    (void)lock_slow(nullptr);
  }

  // Requires: the calling thread is not in an interrupt handler: it has no business owning
  // anything.
  [[nodiscard]] bool try_lock() noexcept {
    std::uintptr_t expected = 0;
    if (!m_state.compare_exchange_strong(expected, word_of(hw::percpu::current_thread()),
                                         std::memory_order_acquire, std::memory_order_relaxed)) {
      return false;
    }

    note_owner_cpu();
    return true;
  }

  // Requires: as for lock().
  [[nodiscard]] bool try_lock_for(klib::Duration timeout) noexcept;

  // Requires: the calling thread holds it. Not necessarily from the same CPU it took it on.
  void unlock() noexcept {
    std::uintptr_t expected = word_of(hw::percpu::current_thread());
    if (!m_state.compare_exchange_strong(expected, 0, std::memory_order_release,
                                         std::memory_order_relaxed)) [[unlikely]] {
      unlock_slow();
    }
  }

  // Updates a live thread's base priority, recomputes its effective priority with PI donations, and
  // propagates any change if the thread is currently waiting on a Mutex. Requires: thread stays
  // alive for the duration of the call, and interrupts are enabled.
  static void set_base_priority(Thread& thread, Priority priority) noexcept;

  [[nodiscard]] Thread* owner() const noexcept {
    return owner_of(m_state.load(std::memory_order_relaxed));
  }
};
}  // namespace kernel::sched

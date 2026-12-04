#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>

#include "hal/timer/timer.hpp"
#include "sched/eevdf.hpp"
#include "sched/priority.hpp"
#include "utils/linked_list.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::sched {
class Thread;
class NumaDomain;

struct RunQueueTag;
struct ReapQueueTag;

enum class PickMode : std::uint8_t {
  Voluntary,  // It is blocking or leaving, or just wants the decision taken again.
  Yield,      // It would like the others to go first, but stays runnable.
  Preempted,  // An interrupt caught it. It stays runnable, whatever state it was preparing for.
};

class alignas(std::hardware_destructive_interference_size) RunQueue {
  // TestRunner -> RealTime.
  static constexpr std::uint32_t RT_LEVELS = 2;

  // While fair threads wait, RealTime threads get RT_RUNTIME_NS of every RT_PERIOD_NS, as in
  // Linux. With nothing else to run they keep the CPU. TestRunner is the kernel's own, and goes
  // unchecked. See docs/scheduler.md.
  static constexpr std::uint32_t BUDGETED_RT_LEVEL = 1;
  static constexpr std::uint64_t RT_PERIOD_NS = 1'000'000'000;
  static constexpr std::uint64_t RT_RUNTIME_NS = 950'000'000;

  // How many threads a thief looks at. Pinned ones cannot be taken, and a queue full of them
  // should not hold the victim's lock for long.
  static constexpr std::uint32_t STEAL_SCAN_LIMIT = 8;

  struct RtFifo {
    utils::SList<Thread, RunQueueTag> list{};
    Thread* tail{nullptr};
  };

  // Read by other CPUs all the time, and written on every change of the queue. The idle loop
  // monitors the first of these, which is why nothing else that changes often shares its line.
  std::atomic<std::uint32_t> m_waiting{0};    // Threads queued, not counting the running one.
  std::atomic<std::uint32_t> m_stealable{0};  // The queued ones that are not pinned.
  std::atomic<Thread*> m_current{nullptr};
  std::atomic<bool> m_running_realtime{false};  // Says so without touching a thread from afar.
  Thread* m_idle_thread{nullptr};
  NumaDomain* m_domain{nullptr};
  std::uint32_t m_cpu_id{0};
  std::uint32_t m_slot{0};
  std::uint32_t m_capacity{1};  // What the CPU gets done, see balance.hpp.

  alignas(std::hardware_destructive_interference_size) utils::QSpinlock m_lock{};
  bool m_lock_handed_over{false};  // The next thread to run has to release m_lock.

  std::uint64_t m_charged_until_ns{0};  // The running thread has paid for its time until then.
  std::uint64_t m_rt_period_end_ns{0};
  std::uint64_t m_rt_used_ns{0};  // By RealTime threads in this period.

  // A fair thread just woken by one about to block on it (Scheduler::wake(), sync), to pick next
  // if EEVDF allows. Only ever a thread queued here: leaving the queue clears it, and so does the
  // next pick, taken or not.
  Thread* m_next_hint{nullptr};
  std::uint64_t m_switches{0};
  std::atomic<std::uint64_t> m_rng_state{1};

  hw::timer::Timer m_slice_timer{};
  EevdfQueue m_fair{};
  std::array<RtFifo, RT_LEVELS> m_realtime{};
  utils::SList<Thread, ReapQueueTag> m_dead{};
  std::atomic<std::uint32_t> m_dead_count{0};

  // The first RT level that ranks below fair threads right now: RT_LEVELS, or RealTime's once
  // it has used up its budget while fair threads wait.
  [[nodiscard]] std::uint32_t rt_limit_locked() const noexcept;
  [[nodiscard]] std::uint32_t highest_rt_level(std::uint32_t limit = RT_LEVELS) const noexcept;

  void account_added(const Thread& thread) noexcept;
  void account_removed(const Thread& thread) noexcept;

  void push_realtime(Thread& thread, bool at_front) noexcept;
  [[nodiscard]] Thread* pop_realtime(std::uint32_t level) noexcept;
  [[nodiscard]] bool remove_realtime(Thread& thread) noexcept;
  void requeue_current_fair() noexcept;
  void requeue_realtime(Thread& thread, bool at_front) noexcept;

  [[nodiscard]] Thread* find_stealable() noexcept;
  [[nodiscard]] Thread* switch_in(Thread& next, const Thread& prev) noexcept;

 public:
  [[nodiscard]] static constexpr std::uint32_t rt_level(const PriorityClass prio) noexcept {
    switch (prio) {
      case PriorityClass::TestRunner:
        return 0;
      case PriorityClass::RealTime:
        return 1;
      default:
        return RT_LEVELS;
    }
  }

  [[nodiscard]] static std::uint32_t rt_level(const Thread& thread) noexcept;

  constexpr RunQueue() noexcept = default;

  RunQueue(const RunQueue&) = delete;
  RunQueue& operator=(const RunQueue&) = delete;

  void initialize(std::uint32_t cpu_id, NumaDomain* domain, std::uint32_t slot,
                  Thread* idle_thread) noexcept;

  void lock() noexcept { m_lock.lock(); }
  void unlock() noexcept { m_lock.unlock(); }
  void hand_over_lock() noexcept { m_lock_handed_over = true; }

  [[nodiscard]] bool take_lock_handover() noexcept {
    const bool handed_over = m_lock_handed_over;
    m_lock_handed_over = false;
    return handed_over;
  }

  void update_clock_locked(std::uint64_t now_ns) noexcept;

  // Requires: the thread is not on any queue, and has left whatever CPU it was on.
  bool enqueue_locked(Thread& thread) noexcept;
  bool remove_locked(Thread& thread) noexcept;
  void hint_next_locked(Thread& thread) noexcept;

  // Requires: the thread last ran here, and is not on its way somewhere: see
  // Thread::mark_migrating(). The clock is up to date.
  void set_priority_locked(Thread& thread, Priority priority) noexcept;

  // prev has blocked, and next, woken just now (unblocked to Ready, cpu_id here), takes its place
  // straight away if it's fair and eligible, without going through the queue: an IPC partner's
  // direct switch. Otherwise next is enqueued and the queue picks. Returns what runs next.
  [[nodiscard]] Thread* hand_over_locked(Thread& prev, Thread& next) noexcept;
  [[nodiscard]] Thread* pick_next_locked(Thread& prev,
                                         PickMode mode = PickMode::Voluntary) noexcept;
  [[nodiscard]] bool should_switch_locked() noexcept;

  // Requires: interrupts are off.
  [[nodiscard]] Thread* try_steal(std::uint32_t enough, std::uint32_t thief) noexcept;
  std::size_t drain_dead() noexcept;

  // Requires: the lock is held, by the thread that a switch handed it to: every thread on the list
  // has left its CPU then.
  [[nodiscard]] utils::SList<Thread, ReapQueueTag> take_dead_locked() noexcept {
    m_dead_count.store(0, std::memory_order_relaxed);
    return std::move(m_dead);
  }

  [[nodiscard]] bool has_dead_threads() const noexcept {
    return m_dead_count.load(std::memory_order_acquire) != 0;
  }

  // When the slice timer should go off, from the queue's clock: the end of a fair slice while
  // others wait, the end of RealTime's budget while fair threads wait, or the end of the period
  // that holds RealTime back. Nothing if none of that applies.
  [[nodiscard]] std::optional<std::uint64_t> timer_delay_locked() const noexcept;
  [[nodiscard]] bool wants_timer_locked() noexcept { return timer_delay_locked().has_value(); }
  [[nodiscard]] hw::timer::Timer& slice_timer() noexcept { return m_slice_timer; }
  [[nodiscard]] bool is_ready() const noexcept { return m_idle_thread != nullptr; }
  [[nodiscard]] Thread* current() const noexcept {
    return m_current.load(std::memory_order_acquire);
  }

  [[nodiscard]] Thread* idle_thread() const noexcept { return m_idle_thread; }
  [[nodiscard]] std::uint32_t waiting() const noexcept {
    return m_waiting.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint32_t spare() const noexcept {
    const std::uint32_t stealable = m_stealable.load(std::memory_order_acquire);
    return stealable + (stealable != 0 && m_running_realtime.load(std::memory_order_acquire));
  }

  [[nodiscard]] const std::atomic<std::uint32_t>* idle_word() const noexcept { return &m_waiting; }
  [[nodiscard]] std::uint32_t load() const noexcept {
    return waiting() + (current() != m_idle_thread ? 1 : 0);
  }

  [[nodiscard]] std::uint32_t capacity() const noexcept { return m_capacity; }
  void set_capacity(const std::uint32_t capacity) noexcept { m_capacity = capacity; }
  void publish_idle() const noexcept;

  [[nodiscard]] std::uint64_t next_random() noexcept;
  [[nodiscard]] std::uint32_t cpu_id() const noexcept { return m_cpu_id; }
  [[nodiscard]] std::uint32_t slot() const noexcept { return m_slot; }
  [[nodiscard]] NumaDomain* domain() const noexcept { return m_domain; }
  [[nodiscard]] std::uint64_t switches() const noexcept { return m_switches; }
  [[nodiscard]] const EevdfQueue& fair() const noexcept { return m_fair; }
};
}  // namespace kernel::sched

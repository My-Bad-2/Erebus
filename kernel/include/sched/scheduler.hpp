#pragma once

#include <cstdint>
#include <expected>

#include "core/errors.hpp"
#include "hal/smp/percpu.hpp"
#include "sched/numa_domain.hpp"
#include "sched/runqueue.hpp"
#include "sched/thread.hpp"
#include "utils/assert.hpp"

namespace kernel::sched {
// Requires: preemption is off from the first add() until wake_all() is done.
class WakeList {
  Thread* m_first{nullptr};
  Thread* m_last{nullptr};

 public:
  constexpr WakeList() noexcept = default;

  WakeList(const WakeList&) = delete;
  WakeList& operator=(const WakeList&) = delete;

  ~WakeList() noexcept { KASSERT(m_first == nullptr); }

  void add(Thread& thread) noexcept;

  // sync: the caller is about to block, on what these threads do next (Scheduler::wake()).
  void wake_all(bool sync = false) noexcept;
};

// Lets an exit request end a wait the calling user thread starts: Scheduler::request_exit() wakes
// a killable thread, and the wait's condition asks killed(). A kernel thread decides for itself
// when to stop, so it waits as before. See docs/capabilities-and-ipc.md, "Giving up on exit".
class KillableWait {
  Thread* m_self;
  bool m_killable;

 public:
  explicit KillableWait(bool allowed = true) noexcept;
  ~KillableWait() noexcept;

  KillableWait(const KillableWait&) = delete;
  KillableWait& operator=(const KillableWait&) = delete;

  [[nodiscard]] bool killed() const noexcept;
};

class Scheduler {
  // Everything that takes the CPU away from the running thread comes through here.
  static void switch_away(PickMode mode) noexcept;

 public:
  // Requires: called once, on the BSP, once the registry and the per-node areas exist and the BSP
  // has its boot thread.
  static void initialize() noexcept;

  // Requires: initialize() is done and the CPU has its boot thread, but is not online yet.
  static void initialize_cpu() noexcept;

  // Requires: called once, on the BSP, after the last of them came online.
  static void finish_bring_up() noexcept;
  [[nodiscard]] static bool is_initialized() noexcept;
  [[nodiscard]] static auto enqueue(Thread* thread) noexcept -> std::expected<void, Error>;

  // Requires: thread is not gone yet, which is up to whatever list the caller found it on.
  // sync: the caller is about to block, waiting for what thread does next, as an IPC caller does.
  // Then the thread comes to the caller's CPU, if it may run there, and runs next if EEVDF lets
  // it: the CPU goes straight from one to the other. See docs/scheduler.md.
  static bool wake(Thread* thread, bool sync = false) noexcept;

  // Requires: thread is not gone yet.
  static void apply_priority(Thread& thread, Priority priority) noexcept;
  static void prepare_to_block() noexcept;
  static void cancel_block() noexcept;
  static void schedule() noexcept;

  // The calling thread blocks, and next, blocked until now and last run on this CPU, runs at once:
  // an IPC partner's direct switch, with one run-queue lock and no trip through the queue when
  // EEVDF allows it. Returns once the caller runs again. False, with nothing done, when next was
  // last on another CPU, or is no longer blocked: the caller wakes it the usual way then.
  // On true, next was let go of before the switch: the caller may be away for long, and a next
  // that runs and ends can't be reaped while it's retained.
  // Requires: the caller retained next (Thread::retain()), called prepare_to_block(), and may
  // sleep.
  [[nodiscard]] static bool hand_over_to(Thread& next) noexcept;
  static void yield() noexcept;
  [[noreturn]] static void exit_current() noexcept;

  // Requires: interrupts are off, and the calling thread is about to go to ring 3.
  static void return_to_user() noexcept;
  static void request_exit(Thread& thread) noexcept;
  [[noreturn]] static void enter_idle_loop() noexcept;

  // Requires: the caller is the CPU's idle thread.
  static void idle_step() noexcept;

  // Requires: in interrupt context, with interrupts off.
  static void tick() noexcept;
  static void preempt() noexcept;

  // Requires: interrupts are off.
  static void handle_ast() noexcept;
  static void finish_switch() noexcept;

  [[nodiscard]] static std::uint32_t select_target_cpu(const Thread* thread) noexcept;
  [[nodiscard]] static std::uint32_t sync_target_cpu(const Thread* thread) noexcept;

  [[nodiscard, gnu::always_inline]] static RunQueue& cpu_runqueue(std::uint32_t cpu_id) noexcept {
    return hw::percpu::cpu_area(cpu_id)->runqueue;
  }

  [[nodiscard]] static NumaDomain& numa_domain(std::uint32_t node_id) noexcept;
};
}  // namespace kernel::sched

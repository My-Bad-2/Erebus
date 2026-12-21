module;

#include <macros/assert.hpp>

export module erebus.kernel:sched_core;

export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;
export import :thread;
export import :percpu;

export namespace kernel::utils {
template <typename T>
concept BasicLockable = requires(T& a) {
  { a.lock() } noexcept -> std::same_as<void>;
  { a.unlock() } noexcept -> std::same_as<void>;
};

template <typename T>
concept SharedLockable = requires(T& a) {
  { a.read_lock() } noexcept -> std::same_as<void>;
  { a.read_unlock() } noexcept -> std::same_as<void>;
};

template <typename T>
concept ExclusiveLockable = requires(T& a) {
  { a.write_lock() } noexcept -> std::same_as<void>;
  { a.write_unlock() } noexcept -> std::same_as<void>;
};

template <BasicLockable LockType>
class [[nodiscard]] NakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit NakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.lock();
  }

  [[gnu::always_inline]] ~NakedGuard() noexcept { m_lock.unlock(); }

  NakedGuard(const NakedGuard&) = delete ("Lock guards cannot be copied");
  NakedGuard& operator=(const NakedGuard&) = delete ("Lock guards cannot be copied");
  NakedGuard(NakedGuard&&) = delete ("Lock guards cannot be moved");
  NakedGuard& operator=(NakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <BasicLockable LockType>
class [[nodiscard]] PreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit PreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.lock();
  }

  [[gnu::always_inline]] ~PreemptGuard() noexcept {
    m_lock.unlock();
    hw::percpu::preempt_enable();
  }

  PreemptGuard(const PreemptGuard&) = delete ("Lock guards cannot be copied");
  PreemptGuard& operator=(const PreemptGuard&) = delete ("Lock guards cannot be copied");
  PreemptGuard(PreemptGuard&&) = delete ("Lock guards cannot be moved");
  PreemptGuard& operator=(PreemptGuard&&) = delete ("Lock guards cannot be moved");
};

template <BasicLockable LockType>
class [[nodiscard]] IrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit IrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.lock();
  }

  [[gnu::always_inline]] ~IrqSaveGuard() noexcept {
    m_lock.unlock();
    // Restore IRQs before preempt_enable() so any reschedule happens with IRQs restored
    // while preempt_count > 0 keeps us pinned to this CPU.
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  IrqSaveGuard(const IrqSaveGuard&) = delete ("Lock guards cannot be copied");
  IrqSaveGuard& operator=(const IrqSaveGuard&) = delete ("Lock guards cannot be copied");
  IrqSaveGuard(IrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  IrqSaveGuard& operator=(IrqSaveGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedPreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit SharedPreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedPreemptGuard() noexcept {
    m_lock.read_unlock();
    hw::percpu::preempt_enable();
  }

  SharedPreemptGuard(const SharedPreemptGuard&) = delete ("Lock guards cannot be copied");
  SharedPreemptGuard& operator=(const SharedPreemptGuard&) =
      delete ("Lock guards cannot be copied");
  SharedPreemptGuard(SharedPreemptGuard&&) = delete ("Lock guards cannot be moved");
  SharedPreemptGuard& operator=(SharedPreemptGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedIrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit SharedIrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedIrqSaveGuard() noexcept {
    m_lock.read_unlock();
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  SharedIrqSaveGuard(const SharedIrqSaveGuard&) = delete ("Lock guards cannot be copied");
  SharedIrqSaveGuard& operator=(const SharedIrqSaveGuard&) =
      delete ("Lock guards cannot be copied");
  SharedIrqSaveGuard(SharedIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  SharedIrqSaveGuard& operator=(SharedIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedNakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit SharedNakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedNakedGuard() noexcept { m_lock.read_unlock(); }

  SharedNakedGuard(const SharedNakedGuard&) = delete ("Lock guards cannot be copied");
  SharedNakedGuard& operator=(const SharedNakedGuard&) = delete ("Lock guards cannot be copied");
  SharedNakedGuard(SharedNakedGuard&&) = delete ("Lock guards cannot be moved");
  SharedNakedGuard& operator=(SharedNakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusiveNakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit ExclusiveNakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusiveNakedGuard() noexcept { m_lock.write_unlock(); }

  ExclusiveNakedGuard(const ExclusiveNakedGuard&) = delete ("Lock guards cannot be copied");
  ExclusiveNakedGuard& operator=(const ExclusiveNakedGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusiveNakedGuard(ExclusiveNakedGuard&&) = delete ("Lock guards cannot be moved");
  ExclusiveNakedGuard& operator=(ExclusiveNakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusivePreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit ExclusivePreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusivePreemptGuard() noexcept {
    m_lock.write_unlock();
    hw::percpu::preempt_enable();
  }

  ExclusivePreemptGuard(const ExclusivePreemptGuard&) = delete ("Lock guards cannot be copied");
  ExclusivePreemptGuard& operator=(const ExclusivePreemptGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusivePreemptGuard(ExclusivePreemptGuard&&) = delete ("Lock guards cannot be moved");
  ExclusivePreemptGuard& operator=(ExclusivePreemptGuard&&) =
      delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusiveIrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit ExclusiveIrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusiveIrqSaveGuard() noexcept {
    m_lock.write_unlock();
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  ExclusiveIrqSaveGuard(const ExclusiveIrqSaveGuard&) = delete ("Lock guards cannot be copied");
  ExclusiveIrqSaveGuard& operator=(const ExclusiveIrqSaveGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusiveIrqSaveGuard(ExclusiveIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  ExclusiveIrqSaveGuard& operator=(ExclusiveIrqSaveGuard&&) =
      delete ("Lock guards cannot be moved");
};

class [[nodiscard]] IrqDisableGuard {
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit IrqDisableGuard() noexcept : m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
  }

  [[gnu::always_inline]] ~IrqDisableGuard() noexcept {
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  IrqDisableGuard(const IrqDisableGuard&) = delete ("Lock guards cannot be copied");
  IrqDisableGuard& operator=(const IrqDisableGuard&) = delete ("Lock guards cannot be copied");
  IrqDisableGuard(IrqDisableGuard&&) = delete ("Lock guards cannot be moved");
  IrqDisableGuard& operator=(IrqDisableGuard&&) = delete ("Lock guards cannot be moved");
};
}  // namespace kernel::utils

export namespace kernel::utils {
template <BasicLockable LockType>
class [[nodiscard]] FpuGuard {
  // In this order: the first FPU use of a thread allocates its save area, which takes its time
  // and must not happen with the lock held.
  sched::Thread* m_thread{sched::current()};
  bool m_context_ready;
  PreemptGuard<LockType> m_preempt_guard;
  sched::KernelFpuSection m_section{sched::KernelFpuSection::Nested};

  [[nodiscard]] bool prepare_context(bool amx) const noexcept {
    // Before the CPU has a thread there is nobody whose registers these could be.
    if (m_thread == nullptr) {
      return !amx;
    }

    if (m_thread->in_kernel_fpu()) {
      return !amx || m_thread->uses_amx();
    }

    return (amx ? m_thread->request_amx_context() : m_thread->enable_fpu_context()).has_value();
  }

 public:
  explicit FpuGuard(LockType& lock, bool require_amx = false) noexcept
      : m_context_ready(prepare_context(require_amx)), m_preempt_guard{lock} {
    if (m_thread != nullptr && m_context_ready) {
      m_section = m_thread->begin_kernel_fpu();
    }
  }

  ~FpuGuard() noexcept {
    if (m_thread != nullptr && m_context_ready) {
      m_thread->end_kernel_fpu(m_section);
    }
  }

  [[nodiscard]] bool context_ready() const noexcept { return m_context_ready; }

  FpuGuard(const FpuGuard&) = delete;
  FpuGuard& operator=(const FpuGuard&) = delete;
};
}  // namespace kernel::utils

export namespace kernel::sched {
struct MutexWaiter : klib::AvlNode {
  MutexWaiter(Thread* owner, Mutex* wanted, bool can_give_up) noexcept
      : thread(owner), mutex(wanted), has_time_limit(can_give_up) {}

  Thread* thread;
  Mutex* mutex;
  bool has_time_limit;  // It leaves by itself sooner or later, whatever else happens.
  bool granted{false};  // The last owner gave it the lock, see docs/synchronization.md.
  Priority priority{};  // The order in line. Changes only while out of the tree.
};

class Mutex : public klib::SListNode<Mutex, HeldMutexTag> {
  static constexpr std::uintptr_t WAITERS = 1u << 0;  // Unlocking has to look at the line.
  static constexpr std::uintptr_t HANDOFF = 1u << 1;  // The next owner is the first in line.
  static constexpr std::uintptr_t FLAGS = WAITERS | HANDOFF;

  struct Order {
    [[nodiscard]] static bool less(const MutexWaiter& a, const MutexWaiter& b) noexcept {
      return a.priority > b.priority;
    }
  };

  using Line = klib::AvlTree<MutexWaiter, Order>;

  std::atomic<std::uintptr_t> m_state{0};

  // Where the owner took the lock, for whoever is deciding whether to wait for it. All this is good
  // for is telling that the owner is running, and it is out of date at worst: see spin_on_owner().
  std::atomic<std::uint32_t> m_owner_cpu{0};

  utils::QSpinlock m_wait_lock{};
  Line m_line{};
  Priority m_donation{};  // What it lends its owner, while it is on the owner's list.

  [[nodiscard]] static Thread* owner_of(std::uintptr_t state) noexcept {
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

export namespace kernel::sched {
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

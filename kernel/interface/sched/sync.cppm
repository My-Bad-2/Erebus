module;

#include <macros/assert.hpp>

export module erebus.kernel:sched_sync;

export import erebus.base;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;

export namespace kernel::sched {
class WaitQueue {
 public:
  class Waiter {
    friend class WaitQueue;

    Waiter* m_prev{nullptr};
    Waiter* m_next{nullptr};
    Thread* m_thread{current()};
    std::atomic<bool> m_queued{false};

   public:
    Waiter() noexcept = default;

    Waiter(const Waiter&) = delete;
    Waiter& operator=(const Waiter&) = delete;

    [[nodiscard]] bool is_queued() const noexcept {
      return m_queued.load(std::memory_order_acquire);
    }
  };

 private:
  utils::QSpinlock m_lock{};
  std::atomic<std::uint32_t> m_count{0};
  Waiter* m_head{nullptr};
  Waiter* m_tail{nullptr};

  void link_locked(Waiter& waiter) noexcept;
  void unlink_locked(const Waiter& waiter) noexcept;
  std::uint32_t collect_locked(WakeList& wakes, std::uint32_t max) noexcept;

 public:
  static constexpr std::uint32_t ALL = std::numeric_limits<std::uint32_t>::max();

  constexpr WaitQueue() noexcept = default;
  WaitQueue(const WaitQueue&) = delete;
  WaitQueue& operator=(const WaitQueue&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  template <std::predicate Pred>
  void wait(Pred&& pred) noexcept {
    if (pred()) {
      return;
    }

    Waiter waiter;
    while (true) {
      prepare(waiter);
      if (pred()) {
        break;
      }

      Scheduler::schedule();

      // The usual way back here: a wake, for a condition that holds. This is what saves it from
      // going back in line, through the lock, only to leave again.
      if (!waiter.is_queued() && pred()) {
        break;
      }
    }

    (void)finish(waiter);
  }

  template <std::predicate Pred>
  [[nodiscard]] bool wait_until(klib::TimePoint deadline, Pred&& pred) noexcept {
    if (pred()) {
      return true;
    }

    Alarm alarm{deadline};
    Waiter waiter;

    while (true) {
      prepare(waiter);
      if (pred()) {
        (void)finish(waiter);
        return true;
      }

      if (alarm.rang()) {
        (void)finish(waiter);
        return pred();
      }

      Scheduler::schedule();

      if (!waiter.is_queued() && pred()) {
        (void)finish(waiter);
        return true;
      }
    }
  }

  template <std::predicate Pred>
  [[nodiscard]] bool wait_for(klib::Duration timeout, Pred&& pred) noexcept {
    return wait_until(drivers::SystemClock::now().saturating_add(timeout),
                      std::forward<Pred>(pred));
  }

  // Requires: the calling thread owns waiter, and can sleep.
  void prepare(Waiter& waiter) noexcept;

  bool finish(Waiter& waiter) noexcept;

  std::uint32_t wake(std::uint32_t count) noexcept;
  // Same as wake(), when the caller already issued a seq_cst RMW/fence after updating state.
  std::uint32_t wake_ordered(std::uint32_t count) noexcept;

  std::uint32_t wake_one() noexcept { return wake(1); }
  std::uint32_t wake_one_ordered() noexcept { return wake_ordered(1); }
  std::uint32_t wake_all() noexcept { return wake(ALL); }

  template <std::invocable Update>
  std::uint32_t wake_all_after(Update&& update) noexcept {
    WakeList wakes;
    std::uint32_t woken;

    hw::percpu::preempt_disable();
    {
      utils::IrqSaveGuard guard{m_lock};
      update();
      woken = collect_locked(wakes, ALL);
    }

    wakes.wake_all();
    hw::percpu::preempt_enable();
    return woken;
  }

  void synchronize() noexcept { utils::IrqSaveGuard guard{m_lock}; }

  [[nodiscard]] std::uint32_t waiters() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::sched

export namespace kernel::sched {
class Completion {
  std::atomic<bool> m_done{false};
  WaitQueue m_waiters{};

  void settle() noexcept { m_waiters.synchronize(); }

 public:
  constexpr Completion() noexcept = default;

  Completion(const Completion&) = delete;
  Completion& operator=(const Completion&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void wait() noexcept {
    m_waiters.wait([this] { return m_done.load(std::memory_order_acquire); });
    settle();
  }

  [[nodiscard]] bool wait_for(klib::Duration timeout) noexcept {
    bool done =
        m_waiters.wait_for(timeout, [this] { return m_done.load(std::memory_order_acquire); });

    if (done) {
      settle();
    }

    return done;
  }

  void complete_all() noexcept {
    (void)m_waiters.wake_all_after([this] { m_done.store(true, std::memory_order_release); });
  }

  [[nodiscard]] bool is_done() const noexcept { return m_done.load(std::memory_order_acquire); }

  // Requires: nothing is waiting or about to complete it.
  void reset() noexcept { m_done.store(false, std::memory_order_relaxed); }
};

class Latch {
  std::atomic<std::ptrdiff_t> m_left;
  Completion m_done{};

 public:
  explicit Latch(std::ptrdiff_t count) noexcept : m_left(count) {
    KASSERT(count >= 0);
    if (count == 0) {
      m_done.complete_all();
    }
  }

  Latch(const Latch&) = delete;
  Latch& operator=(const Latch&) = delete;

  void count_down(std::ptrdiff_t count = 1) noexcept {
    KASSERT(count > 0);
    std::ptrdiff_t prev = m_left.fetch_sub(count, std::memory_order_acq_rel);
    KASSERT(count <= prev);
    if (prev == count) {
      m_done.complete_all();
    }
  }

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void wait() noexcept { m_done.wait(); }
  [[nodiscard]] bool wait_for(klib::Duration timeout) noexcept { return m_done.wait_for(timeout); }

  [[nodiscard]] bool is_done() const noexcept { return m_done.is_done(); }
};
}  // namespace kernel::sched

export namespace kernel::sched {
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

export namespace kernel::sched {
class Semaphore {
  std::atomic<std::ptrdiff_t> m_count;
  WaitQueue m_waiters{};

  void pass_on() noexcept;

 public:
  explicit Semaphore(std::ptrdiff_t initial = 0) noexcept : m_count(initial) {
    KASSERT(initial >= 0);
  }

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void acquire() noexcept;
  [[nodiscard]] bool try_acquire() noexcept;

  // Requires: as for acquire().
  [[nodiscard]] bool try_acquire_for(klib::Duration timeout) noexcept;
  void release(std::ptrdiff_t count = 1) noexcept;
  [[nodiscard]] std::ptrdiff_t available() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::sched

export namespace kernel::sched {
class WorkerPool;

class WorkItem {
 public:
  using Callback = void (*)(void* context) noexcept;

  constexpr explicit WorkItem(Callback callback, void* context = nullptr) noexcept
      : m_callback(callback), m_context(context) {}

  WorkItem(const WorkItem&) = delete;
  WorkItem& operator=(const WorkItem&) = delete;

  [[nodiscard]] bool is_pending() const noexcept {
    return m_pool.load(std::memory_order_acquire) != nullptr;
  }

 private:
  friend class WorkerPool;

  Callback m_callback;
  void* m_context;
  WorkItem* m_next{nullptr};                 // In a pool's queue or a worker's hand-over list.
  std::atomic<WorkerPool*> m_pool{nullptr};  // Where it is waiting; null when it is not.
};

class alignas(std::hardware_destructive_interference_size) WorkerPool {
 public:
  struct Stats {
    std::uint32_t workers;    // Running, or about to.
    std::uint32_t idle;       // Of those, waiting for work.
    std::uint64_t completed;  // Callbacks that returned, so far.
  };

  constexpr WorkerPool() noexcept = default;

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  void start(std::uint32_t node_id, std::uint32_t max_workers) noexcept;

  bool queue(WorkItem& item) noexcept;

  bool cancel(WorkItem& item) noexcept;

  // Requires: the calling thread can sleep, and is not running item.
  void flush(WorkItem& item) noexcept;

  [[nodiscard]] Stats stats() noexcept;

  [[nodiscard]] std::uint32_t node() const noexcept { return m_node; }

 private:
  struct Worker;

  // How long a worker beyond the first waits for work before it goes away. Long, as its wait is a
  // timer that idle CPUs would otherwise not have.
  static constexpr klib::Duration RETIRE_AFTER = klib::Duration::seconds(30);
  static constexpr std::uint32_t MIN_WORKERS = 1;

  static void worker_main(WorkerPool* pool) noexcept;
  void run_worker() noexcept;
  [[nodiscard]] WorkItem* take_locked(Worker& self) noexcept;
  [[nodiscard]] Worker* running_locked(const WorkItem& item) const noexcept;
  [[nodiscard]] bool wait_for_work() noexcept;
  void spawn_worker() noexcept;

  utils::QSpinlock m_lock{};
  WorkItem* m_head{nullptr};
  WorkItem* m_tail{nullptr};
  Worker* m_busy{nullptr};  // Workers with an item, for running_locked().

  std::atomic<std::uint32_t> m_queued{0};  // Items in the queue, for idle workers to look at.
  std::uint32_t m_workers{0};
  std::uint32_t m_idle{0};
  std::uint32_t m_max_workers{0};
  std::uint32_t m_next_name{0};
  std::uint32_t m_node{0};
  bool m_spawning{false};
  std::uint64_t m_completed{0};

  WaitQueue m_idle_wq{};   // Workers waiting for work.
  WaitQueue m_flush_wq{};  // flush() waiting for an item to be done.
};

namespace workqueue {
// Requires: the scheduler runs on every CPU. Called once.
void initialize() noexcept;

// Requires: initialize() is done, and the node exists.
[[nodiscard]] WorkerPool& pool(std::uint32_t node_id) noexcept;
bool queue(WorkItem& item) noexcept;
bool queue_on(std::uint32_t node_id, WorkItem& item) noexcept;
}  // namespace workqueue
}  // namespace kernel::sched

export namespace kernel::utils::rcu {
class alignas(std::hardware_destructive_interference_size) SleepableDomain {
 public:
  constexpr SleepableDomain() noexcept = default;

  SleepableDomain(const SleepableDomain&) = delete ("SleepableDomain cannot be copied");
  SleepableDomain& operator=(const SleepableDomain&) = delete ("SleepableDomain cannot be copied");
  SleepableDomain(SleepableDomain&&) = delete ("SleepableDomain cannot be moved");
  SleepableDomain& operator=(SleepableDomain&&) = delete ("SleepableDomain cannot be moved");

  [[nodiscard]] bool initialize() noexcept;

  // Requires: nobody is in a read section of the domain, or in synchronize(), and nobody will be.
  void destroy() noexcept;

  [[nodiscard, gnu::always_inline]] std::uint32_t read_lock() noexcept {
    std::uint32_t generation = m_generation.load(std::memory_order_relaxed) & 1u;
    counters().locks[generation].fetch_add(1, std::memory_order_seq_cst);
    return generation;
  }

  [[gnu::always_inline]] void read_unlock(std::uint32_t token) noexcept {
    counters().unlocks[token & 1u].fetch_add(1, std::memory_order_seq_cst);
  }

  // Requires: the calling thread can sleep, and is not in a read section of this domain.
  void synchronize() noexcept;

  [[nodiscard]] bool has_readers(std::uint32_t generation) const noexcept;

 private:
  struct alignas(std::hardware_destructive_interference_size) Counters {
    std::array<std::atomic<std::uint64_t>, 2> locks{};
    std::array<std::atomic<std::uint64_t>, 2> unlocks{};
  };

  // Any CPU's counters are correct. The caller's keep the cache line local.
  [[nodiscard, gnu::always_inline]] Counters& counters() noexcept {
    Counters* per_cpu = m_per_cpu.load(std::memory_order_acquire);
    return per_cpu != nullptr ? per_cpu[hw::percpu::id()] : m_shared;
  }

  void wait_until_drained(std::uint32_t generation) const noexcept;

  std::atomic<Counters*> m_per_cpu{nullptr};
  std::uint32_t m_cpu_count{0};  // Entries in m_per_cpu.
  std::atomic<std::uint32_t> m_generation{0};
  sched::Mutex m_sync{};
  Counters m_shared{};  // Before initialize(), and for readers that started before it.
};

class [[nodiscard]] SleepableReadGuard {
  SleepableDomain& m_domain;
  std::uint32_t m_token;

 public:
  [[gnu::always_inline]] explicit SleepableReadGuard(SleepableDomain& domain) noexcept
      : m_domain(domain), m_token(domain.read_lock()) {}

  [[gnu::always_inline]] ~SleepableReadGuard() noexcept { m_domain.read_unlock(m_token); }

  SleepableReadGuard(const SleepableReadGuard&) = delete ("SleepableReadGuard cannot be copied");
  SleepableReadGuard& operator=(const SleepableReadGuard&) =
      delete ("SleepableReadGuard cannot be copied");
  SleepableReadGuard(SleepableReadGuard&&) = delete ("SleepableReadGuard cannot be moved");
  SleepableReadGuard& operator=(SleepableReadGuard&&) =
      delete ("SleepableReadGuard cannot be moved");

  static constexpr void is_rcu_read_guard_witness() noexcept {}
};
}  // namespace kernel::utils::rcu

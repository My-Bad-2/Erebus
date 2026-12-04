#pragma once

#include <atomic>
#include <cstdint>

#include "sched/wait_queue.hpp"
#include "utils/lock.hpp"

namespace kernel::sched {
class WorkerPool;

class WorkItem {
 public:
  using Callback = void (*)(void* context) noexcept;

  constexpr explicit WorkItem(const Callback callback, void* context = nullptr) noexcept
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

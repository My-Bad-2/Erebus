module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;

namespace kernel::sched::reaper {
namespace {
utils::QSpinlock g_lock{};
klib::SList<Thread, ReapQueueTag> g_zombies{};
WaitQueue g_reap_wq{};
std::atomic<std::uint32_t> g_pending{0};
std::atomic<std::uint64_t> g_reaped{0};

void reaper_loop() noexcept {
  while (true) {
    g_reap_wq.wait([] { return g_pending.load(std::memory_order_acquire) != 0; });

    klib::SList<Thread, ReapQueueTag> dead;
    {
      utils::IrqSaveGuard guard{g_lock};
      dead = std::move(g_zombies);
    }

    std::uint32_t processed = 0;
    std::uint32_t destroyed_ok = 0;
    while (!dead.empty()) {
      Thread* thread = dead.pop_front();
      ThreadId tid = thread->tid();

      if (auto destroyed = Thread::destroy(thread); !destroyed) [[unlikely]] {
        utils::logger::warn("kreaperd: cannot destroy thread {}: {:#x}\n", tid,
                            std::to_underlying(destroyed.error()));
      } else {
        ++destroyed_ok;
      }

      ++processed;
    }

    g_reaped.fetch_add(destroyed_ok, std::memory_order_relaxed);
    g_pending.fetch_sub(processed, std::memory_order_release);
  }
}
}  // namespace

void initialize() noexcept {
  auto thread = Thread::spawn_kernel(
      "kreaperd", [] noexcept { reaper_loop(); },
      ThreadCreateOptions{.priority = PriorityClass::Background});
  if (!thread || !Scheduler::enqueue(*thread)) {
    utils::logger::fatal("sched: cannot start kreaperd\n");
  }
}

void enqueue_dead(klib::SList<Thread, ReapQueueTag>& dead) noexcept {
  if (dead.empty()) {
    return;
  }

  std::uint32_t count = 0;
  bool was_idle;
  {
    utils::IrqSaveGuard guard{g_lock};
    while (!dead.empty()) {
      g_zombies.push_front(*dead.pop_front());
      ++count;
    }

    was_idle = g_pending.fetch_add(count, std::memory_order_release) == 0;
  }

  // One wake for a whole batch: the reaper takes everything that is there when it looks.
  if (was_idle) {
    (void)g_reap_wq.wake_one();
  }
}

void enqueue_dead(Thread* thread) noexcept {
  if (thread == nullptr) [[unlikely]] {
    return;
  }

  klib::SList<Thread, ReapQueueTag> one;
  one.push_front(*thread);
  enqueue_dead(one);
}

std::uint64_t reaped_count() noexcept { return g_reaped.load(std::memory_order_relaxed); }
std::uint32_t pending_count() noexcept { return g_pending.load(std::memory_order_relaxed); }
}  // namespace kernel::sched::reaper

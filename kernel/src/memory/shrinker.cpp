module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::memory {
namespace {
// Keeps register_shrinker() and unregister_shrinker() out of each other's way. Walks never take it.
utils::QSpinlock g_lock{};
utils::rcu::Ptr<Shrinker> g_shrinkers{};

// Never initialize()d: its readers, the reclaim daemons, rarely overlap, so shared counters do.
utils::rcu::SleepableDomain g_walks{};
}  // namespace

void register_shrinker(Shrinker& shrinker) noexcept {
  utils::IrqSaveGuard guard{g_lock};

  for (const Shrinker* at = g_shrinkers.load_writer_locked(); at != nullptr;
       at = at->m_next.load_writer_locked()) {
    if (at == &shrinker) [[unlikely]] {
      return;
    }
  }

  // Linked in before it is published, with a release, so a walk that finds it finds all of it.
  shrinker.m_next.store(g_shrinkers.load_writer_locked());
  g_shrinkers.store(&shrinker);
}

void unregister_shrinker(const Shrinker& shrinker) noexcept {
  {
    utils::IrqSaveGuard guard{g_lock};

    utils::rcu::Ptr<Shrinker>* link = &g_shrinkers;
    for (Shrinker* at = link->load_writer_locked(); at != &shrinker;
         at = link->load_writer_locked()) {
      if (at == nullptr) [[unlikely]] {
        utils::logger::fatal("Reclaim: unregistering a shrinker that is not registered\n");
      }

      link = &at->m_next;
    }

    // A walk that is at it right now goes on from it to the rest, so its own link stays.
    link->store(shrinker.m_next.load_writer_locked());
  }

  // A walk that can still call it got to it before it was unlinked, so it started before, and
  // this waits for every walk that did.
  g_walks.synchronize();
}

std::size_t run_shrinkers(std::uint32_t node_id) noexcept {
  std::size_t released = 0;

  utils::rcu::SleepableReadGuard walk{g_walks};
  for (const Shrinker* shrinker = g_shrinkers.load(walk); shrinker != nullptr;
       shrinker = shrinker->m_next.load(walk)) {
    released += shrinker->m_callback(node_id, shrinker->m_context);
  }

  return released;
}
}  // namespace kernel::memory

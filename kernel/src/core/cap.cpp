module erebus.kernel;

import std;
import :base;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
namespace {
void run_reclaim(void*) noexcept { reclaim_now(); }

constinit std::atomic<CapObject*> g_dead{nullptr};
constinit sched::WorkItem g_reclaim{&run_reclaim};
}  // namespace

void CapObject::release_ref_slow() noexcept {
  utils::rcu::call_after_grace_period(&CapObject::after_grace_period, this);
}

void CapObject::after_grace_period(void* object) noexcept {
  // In a deferred call, where nothing may sleep, and a destructor may want to. On to the worker.
  auto* self = static_cast<CapObject*>(object);
  CapObject* head = g_dead.load(std::memory_order_relaxed);
  do {
    self->m_next_dead = head;
  } while (!g_dead.compare_exchange_weak(head, self, std::memory_order_release,
                                         std::memory_order_relaxed));

  // False before the workqueues are up, or when the worker is due anyway: either way, whatever
  // runs next takes this along.
  (void)sched::workqueue::queue(g_reclaim);
}

void reclaim_now() noexcept {
  CapObject* dead = g_dead.exchange(nullptr, std::memory_order_acquire);
  while (dead != nullptr) {
    CapObject* next = dead->m_next_dead;
    dead->m_destroy(dead);
    dead = next;
  }
}

void initialize() noexcept {
  CSpace::initialize_cache();
  (void)sched::workqueue::queue(g_reclaim);
}
}  // namespace kernel::core::ipc

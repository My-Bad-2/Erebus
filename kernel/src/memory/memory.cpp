module erebus.kernel;

import :base;
import std;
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
void initialize() {
  std::span memmap(boot::memmap_request.response->entries,
                   boot::memmap_request.response->entry_count);
  std::uint32_t total_cpus = hw::smp::possible_cpus();

  DirectMap::initialize(boot::hhdm_request.response->offset);
  pmm::initialize(memmap, total_cpus);
  heap::initialize();
  vmm::initialize(memmap);
  Quota::initialize_root();
}
}  // namespace kernel::memory
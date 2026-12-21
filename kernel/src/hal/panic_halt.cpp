module erebus.kernel;

import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :pagemap_detail;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw {
void panic_halt() noexcept {
  irq::disable();
  smp::stop_other_cpus();
  dead_loop();
}
}  // namespace kernel::hw

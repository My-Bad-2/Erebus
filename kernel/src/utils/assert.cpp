module erebus.kernel;

import std;
import :base;
import :hal_cpu_io;
import :hal_patch_irq;
import :hal_core;
import :hal_drivers;
import :vm;
import :thread;
import :percpu;
import :pagemap_detail;
import :sched_core;
import :sched_sync;
import :heap_rcu;
import :pmm;
import :vma;
import :proc;
import :devices;
import :ipc_core;
import :ipc_objects;

namespace kernel::utils {
void assertion_failed(const char* condition, std::source_location where) noexcept {
  logger::fatal("Assertion failed: {} ({}:{} in {})\n", condition, where.file_name(), where.line(),
                where.function_name());
}
}  // namespace kernel::utils

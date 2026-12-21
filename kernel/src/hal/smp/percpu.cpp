module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw::percpu {
namespace detail {
constinit PerCpu bsp{};
}  // namespace detail

void install(PerCpu* cpu) noexcept {
  cpu->gdt_table.load();
  write::gs_base(reinterpret_cast<std::uintptr_t>(cpu));
}

void early_initialize() noexcept {
  install(&detail::bsp);

  detail::bsp.info = profile_manager.register_cpu();
  memory::vmm::early_initialize_hw();
}
}  // namespace kernel::hw::percpu

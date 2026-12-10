#include "hal/smp/percpu.hpp"

#include "hal/hal.hpp"
#include "hal/smp/smp.hpp"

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

export module erebus.kernel:priv_driver_caps;

export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :ipc_core;
export import :ipc_objects;
import erebus.base;
import std;

export namespace kernel::core::ipc {
using Guard = utils::IrqSaveGuard<utils::QSpinlock>;

[[nodiscard]] inline bool is_cpu_online(std::uint32_t cpu) noexcept {
  return cpu < hw::smp::possible_cpus() &&
         hw::smp::entry(cpu).state.load(std::memory_order_acquire) == hw::smp::CpuState::Online;
}

[[nodiscard]] inline std::optional<std::size_t> pages_to_bytes(std::size_t count,
                                                               std::size_t page_bytes) noexcept {
  return klib::maths::checked_mul(count, page_bytes);
}
}  // namespace kernel::core::ipc

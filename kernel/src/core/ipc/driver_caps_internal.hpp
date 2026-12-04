#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "hal/smp/smp.hpp"
#include "utils/locks/locks.hpp"
#include "utils/maths.hpp"

namespace kernel::core::ipc {
using Guard = utils::IrqSaveGuard<utils::QSpinlock>;

[[nodiscard]] inline bool is_cpu_online(std::uint32_t cpu) noexcept {
  return cpu < hw::smp::possible_cpus() &&
         hw::smp::entry(cpu).state.load(std::memory_order_acquire) == hw::smp::CpuState::Online;
}

[[nodiscard]] inline std::optional<std::size_t> pages_to_bytes(std::size_t count,
                                                               std::size_t page_bytes) noexcept {
  return utils::maths::checked_mul(count, page_bytes);
}
}  // namespace kernel::core::ipc

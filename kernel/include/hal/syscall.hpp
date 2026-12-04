#pragma once

#include <cstdint>

namespace kernel::hw::syscall {
void initialize() noexcept;
[[nodiscard]] bool is_entry_ip(std::uint64_t rip) noexcept;
}  // namespace kernel::hw::syscall

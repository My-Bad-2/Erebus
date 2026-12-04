#pragma once

#include <cstdint>

#include "hal/interrupts/interrupts.hpp"

namespace kernel::core::syscall {
struct UserReturn {
  std::uint64_t rip;  // The instruction after the SYSCALL.
  std::uint64_t rsp;
  std::uint64_t rflags;
};

// Requires: entry from ring 3, on the thread's kernel stack, with interrupts off and nothing
// else keeping it from sleeping. Returns with interrupts off again.
void handle(hw::interrupts::RegisterContext& regs, const UserReturn& from) noexcept;
}  // namespace kernel::core::syscall

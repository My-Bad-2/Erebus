#pragma once

#include <cstdint>

#include "sys/abi.hpp"

namespace user {
int main() noexcept;
}  // namespace user

namespace user::rt {
inline constexpr int EXIT_ABORTED = -2;
inline constexpr int EXIT_NO_RUNTIME = -3;

[[noreturn]] void exit(int status) noexcept;
[[noreturn]] void abort() noexcept;
[[nodiscard]] std::uint64_t start_argument() noexcept;

// Requires: called by the root task, or by a process whose start argument is 0 or an address.
[[nodiscard]] const sys::BootInfo* boot_info() noexcept;
}  // namespace user::rt

extern "C" {
int atexit(void (*handler)()) noexcept;
[[noreturn]] void abort() noexcept;
}

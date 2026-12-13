#pragma once

#include "sys/abi.hpp"

namespace user::root {
void run_fault_monitor(sys::CapId fault_endpoint) noexcept;
}  // namespace user::root

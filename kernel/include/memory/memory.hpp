#pragma once

#include <cstddef>
#include <erebus/abi.hpp>

namespace kernel::memory {
using ::erebus::abi::PAGE_SHIFT_1GB;
using ::erebus::abi::PAGE_SHIFT_2MB;
using ::erebus::abi::PAGE_SHIFT_4KB;
using ::erebus::abi::PAGE_SIZE;
using ::erebus::abi::PAGE_SIZE_1GB;
using ::erebus::abi::PAGE_SIZE_2MB;

void initialize();
}  // namespace kernel::memory

namespace kernel {
inline constexpr std::size_t KSTACK_SIZE = 4 * memory::PAGE_SIZE;
}  // namespace kernel

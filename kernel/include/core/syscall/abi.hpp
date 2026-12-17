#pragma once

#include <erebus/abi.hpp>

#include "core/errors.hpp"

namespace kernel::core::syscall {
using ::erebus::abi::BootInfo;
using ::erebus::abi::decode_error;
using ::erebus::abi::encode_error;
using ::erebus::abi::Family;
using ::erebus::abi::FAMILY_BITS;
using ::erebus::abi::FAMILY_COUNT;
using ::erebus::abi::family_of;
using ::erebus::abi::FUNCTION_BITS;
using ::erebus::abi::FUNCTION_MASK;
using ::erebus::abi::function_of;
using ::erebus::abi::make_number;
using ::erebus::abi::MAX_LOG_BYTES;
using ::erebus::abi::MemoryInfo;
using ::erebus::abi::Syscall;
}  // namespace kernel::core::syscall

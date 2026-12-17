#pragma once

#include <erebus/errors.hpp>

namespace kernel {
using ::erebus::abi::Error;
using ::erebus::abi::to_string;

[[nodiscard]] constexpr bool IsSuccess(Error e) noexcept { return ::erebus::abi::is_success(e); }
[[nodiscard]] constexpr bool IsError(Error e) noexcept { return ::erebus::abi::is_error(e); }
[[nodiscard]] constexpr std::uint32_t GetErrorSubsystem(Error e) noexcept {
  return ::erebus::abi::error_subsystem(e);
}
}  // namespace kernel
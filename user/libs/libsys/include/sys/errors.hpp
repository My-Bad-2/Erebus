#pragma once

#include <erebus/errors.hpp>
#include <expected>

namespace user::sys {
using ::erebus::abi::decode_error;
using ::erebus::abi::encode_error;
using ::erebus::abi::Error;
using ::erebus::abi::to_string;

template <typename T = void>
using Result = std::expected<T, Error>;
}  // namespace user::sys

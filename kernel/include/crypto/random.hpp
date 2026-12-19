#pragma once

#include <concepts>
#include <crypto/chacha20.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace kernel::crypto {
struct CpuRandomState {
  klib::crypto::ChaChaRng generator{};
  std::uint64_t generation = 0;
};

namespace random {
void initialize() noexcept;
void patch_static_calls() noexcept;
void add_entropy(std::span<const std::byte> data) noexcept;
void fill(std::span<std::byte> out) noexcept;

template <typename T>
  requires(std::integral<T> && !std::is_const_v<T> && !std::is_volatile_v<T>)
[[nodiscard]] T get() noexcept {
  if constexpr (std::same_as<T, bool>) {
    return (get<std::uint8_t>() & 1u) != 0;
  } else {
    T value{};
    fill(std::as_writable_bytes(std::span{&value, 1}));
    return value;
  }
}

[[nodiscard]] std::uint64_t below(std::uint64_t bound) noexcept;
[[nodiscard]] bool has_hardware_seed() noexcept;
}  // namespace random
}  // namespace kernel::crypto
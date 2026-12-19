#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#include "bit/endian.hpp"
#include "internal/compiler.h"

namespace KLIB_NAMESPACE::crypto {
using KLIB_NAMESPACE::endian::load_le32;
using KLIB_NAMESPACE::endian::load_le64;
using KLIB_NAMESPACE::endian::store_le32;
using KLIB_NAMESPACE::endian::store_le64;

namespace detail {
template <typename T>
struct is_span : std::false_type {};

template <typename T, std::size_t Extent>
struct is_span<std::span<T, Extent>> : std::true_type {};

template <typename T>
inline constexpr bool is_span_v = is_span<std::remove_cv_t<T>>::value;
}  // namespace detail

[[gnu::always_inline]] inline void secure_zero(std::span<std::byte> bytes) noexcept {
  if (bytes.empty()) {
    return;
  }

  std::memset(bytes.data(), 0, bytes.size());
  // Prevents dead-store elimination of secret-wiping memset().
  asm volatile("" : : "r"(bytes.data()) : "memory");
}

template <typename T, std::size_t N>
  requires(!std::is_const_v<T> && std::is_trivially_copyable_v<T>)
[[gnu::always_inline]] void secure_zero(std::span<T, N> items) noexcept {
  secure_zero(std::span<std::byte>{std::as_writable_bytes(items)});
}

template <typename T>
  requires(!std::is_const_v<T> && !std::is_pointer_v<T> &&
           !detail::is_span_v<std::remove_cv_t<T>> && std::is_trivially_copyable_v<T>)
[[gnu::always_inline]] void secure_zero(T& object) noexcept {
  secure_zero(std::span<std::byte>{std::as_writable_bytes(std::span{&object, 1})});
}

[[nodiscard]] inline bool equal_constant_time(std::span<const std::byte> a,
                                              std::span<const std::byte> b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }

  std::uint8_t diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    // Keeps the accumulator opaque so the compiler cannot short-circuit on mismatch.
    asm volatile("" : "+r"(diff));
  }

  asm volatile("" : "+r"(diff));
  return diff == 0;
}
}  // namespace KLIB_NAMESPACE::crypto
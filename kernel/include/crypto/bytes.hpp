#pragma once

#include <string.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace kernel::crypto {
namespace detail {
template <typename T>
struct is_span : std::false_type {};

template <typename T, std::size_t Extent>
struct is_span<std::span<T, Extent>> : std::true_type {};

template <typename T>
inline constexpr bool is_span_v = is_span<std::remove_cv_t<T>>::value;
}  // namespace detail

[[nodiscard, gnu::always_inline]] constexpr std::uint32_t load_le32(
    std::span<const std::byte, 4> p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t load_le64(
    std::span<const std::byte, 8> p) noexcept {
  const std::uint64_t low = load_le32(p.first<4>());
  const std::uint64_t high = load_le32(p.last<4>());
  return low | (high << 32);
}

[[gnu::always_inline]] constexpr void store_le32(std::span<std::byte, 4> p,
                                                 std::uint32_t v) noexcept {
  for (int i = 0; i < 4; ++i) {
    p[i] = static_cast<std::byte>(v >> (8 * i) & 0xFF);
  }
}

[[gnu::always_inline]] constexpr void store_le64(std::span<std::byte, 8> p,
                                                 std::uint64_t v) noexcept {
  store_le32(p.first<4>(), static_cast<std::uint32_t>(v));
  store_le32(p.last<4>(), static_cast<std::uint32_t>(v >> 32));
}

[[gnu::always_inline]] inline void secure_zero(std::span<std::byte> bytes) noexcept {
  if (bytes.empty()) {
    return;
  }

  klib::memset(bytes.data(), 0, bytes.size());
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
    asm volatile("" : "+r"(diff));
  }

  const volatile std::uint8_t observed = diff;
  return observed == 0;
}
}  // namespace kernel::crypto

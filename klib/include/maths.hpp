#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE::maths {
template <typename T>
concept UnsignedInt =
    std::unsigned_integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> &&
    !std::same_as<T, char8_t> && !std::same_as<T, char16_t> && !std::same_as<T, char32_t> &&
    !std::same_as<T, wchar_t>;

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr std::optional<T> checked_add(const T a,
                                                                         const T b) noexcept {
  T res{};
  if (__builtin_add_overflow(a, b, &res)) [[unlikely]] {
    return std::nullopt;
  }

  return res;
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr std::optional<T> checked_mul(const T a,
                                                                         const T b) noexcept {
  T res{};
  if (__builtin_mul_overflow(a, b, &res)) [[unlikely]] {
    return std::nullopt;
  }

  return res;
}

template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr T align_down(const T n, const U a) noexcept {
  using W = std::common_type_t<T, U>;
  return static_cast<T>(static_cast<W>(n) & ~(static_cast<W>(a) - W{1}));
}

template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr T align_up(const T n, const U a) noexcept {
  using W = std::common_type_t<T, U>;
  const W mask = static_cast<W>(a) - W{1};
  return static_cast<T>((static_cast<W>(n) + mask) & ~mask);
}

// Overflow-safe variant for upper-bound or untrusted address alignment.
template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr std::optional<T> align_up_checked(const T n,
                                                                              const U a) noexcept {
  if (a == 0 || !std::has_single_bit(a)) [[unlikely]] {
    return std::nullopt;
  }

  using W = std::common_type_t<T, U>;
  const W wn = static_cast<W>(n);
  if (wn == 0) {
    return T{0};
  }

  const W mask = static_cast<W>(a) - W{1};
  const W max_t = static_cast<W>(std::numeric_limits<T>::max());
  if (mask > max_t || wn > max_t - mask) [[unlikely]] {
    return std::nullopt;
  }

  return static_cast<T>((wn + mask) & ~mask);
}

template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr T div_round_up(const T n, const U a) noexcept {
  [[assume(a > 0)]];
  using W = std::common_type_t<T, U>;
  const W wn = static_cast<W>(n);
  const W wa = static_cast<W>(a);
  return static_cast<T>((wn / wa) + static_cast<W>(wn % wa != 0));
}

template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr T div_round_down(const T n, const U a) noexcept {
  [[assume(a > 0)]];
  using W = std::common_type_t<T, U>;
  return static_cast<T>(static_cast<W>(n) / static_cast<W>(a));
}

template <UnsignedInt T, UnsignedInt U>
[[nodiscard, gnu::always_inline]] constexpr bool is_aligned(const T n, const U a) noexcept {
  using W = std::common_type_t<T, U>;
  return (static_cast<W>(n) & (static_cast<W>(a) - W{1})) == 0;
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr T bit_mask(const std::size_t bits) noexcept {
  if (bits >= static_cast<std::size_t>(std::numeric_limits<T>::digits)) {
    return std::numeric_limits<T>::max();
  }

  return static_cast<T>((T{1} << bits) - T{1});
}

template <UnsignedInt T, std::integral... U>
  requires(sizeof...(U) > 0 && (!std::same_as<U, bool> && ...))
[[nodiscard, gnu::always_inline]] constexpr bool has_bits(const T val,
                                                          const U... bit_indices) noexcept {
  [[assume(((static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<U>>(bit_indices)) <
             std::uint64_t{std::numeric_limits<T>::digits}) &&
            ...))]];
  const auto mask = static_cast<T>((T{0} | ... | static_cast<T>(T{1} << bit_indices)));
  return (val & mask) == mask;
}

template <UnsignedInt T, std::integral... U>
  requires(sizeof...(U) > 0 && (!std::same_as<U, bool> && ...))
[[nodiscard, gnu::always_inline]] constexpr bool has_any_bits(const T val,
                                                              const U... bit_indices) noexcept {
  [[assume(((static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<U>>(bit_indices)) <
             std::uint64_t{std::numeric_limits<T>::digits}) &&
            ...))]];
  const auto mask = static_cast<T>((T{0} | ... | static_cast<T>(T{1} << bit_indices)));
  return (val & mask) != 0;
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr T log2(const T val) noexcept {
  [[assume(val != 0)]];
  return static_cast<T>(std::bit_width(val) - 1);
}

template <UnsignedInt T = std::size_t>
[[nodiscard, gnu::always_inline]] constexpr T pow2(const std::size_t exponent) noexcept {
  [[assume(exponent < static_cast<std::size_t>(std::numeric_limits<T>::digits))]];
  return static_cast<T>(T{1} << exponent);
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr bool is_pow2(const T num) noexcept {
  return std::has_single_bit(num);
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr T next_pow2(const T num) noexcept {
  [[assume(num <= static_cast<T>(T{1} << (std::numeric_limits<T>::digits - 1)))]];
  return std::bit_ceil(num);
}

template <UnsignedInt T>
[[nodiscard, gnu::always_inline]] constexpr T prev_pow2(const T num) noexcept {
  return std::bit_floor(num);
}
}  // namespace KLIB_NAMESPACE::maths

module;

#include <macros/compiler.h>

export module erebus.simd:swar;

import std;

export namespace KLIB_NAMESPACE::simd {
template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr T has_zero_byte(T v) noexcept {
  constexpr T ones = static_cast<T>(~T{0}) / 0xFF;
  constexpr T highs = static_cast<T>(ones << 7);
  return static_cast<T>((v - ones) & ~v & highs);
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t zero_bytes(
    std::uint64_t v) noexcept {
  constexpr std::uint64_t lows = 0x7F7F'7F7F'7F7F'7F7Ful;
  return ~(((v & lows) + lows) | v | lows);
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t broadcast_byte(
    std::uint8_t c) noexcept {
  return std::uint64_t{c} * 0x0101'0101'0101'0101ul;
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t low_bits(
    std::uint32_t n) noexcept {
#ifdef __BMI2__
  if !consteval {
    return __builtin_ia32_bzhi_di(~0ul, n);
  }
#endif
  return n >= 64 ? ~0ul : (std::uint64_t{1} << n) - 1;
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t low_bytes(
    std::uint32_t n) noexcept {
  return low_bits(n * 8);
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr unsigned first_set_bit(T mask) noexcept {
  return static_cast<unsigned>(std::countr_zero(mask));
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr T clear_lowest_bit(T mask) noexcept {
  return static_cast<T>(mask & (mask - 1));
}

[[nodiscard, gnu::always_inline]] inline std::uint32_t word_offset(const void* ptr) noexcept {
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr) & 7);
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr int diff_bytes(T v1, T v2) noexcept {
  if constexpr (sizeof(T) == 1) {
    return static_cast<int>(v1) - static_cast<int>(v2);
  } else {
    return std::byteswap(v1) < std::byteswap(v2) ? -1 : 1;
  }
}
}  // namespace KLIB_NAMESPACE::simd

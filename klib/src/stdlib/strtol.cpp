#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include "../include/string.hpp"
#include "ctype.h"
#include "stdlib.h"

namespace KLIB_NAMESPACE {
namespace {
constexpr auto kDigitLut = []() consteval {
  std::array<std::uint8_t, 256> t{};
  t.fill(255);
  for (unsigned c = '0'; c <= '9'; ++c) {
    t[c] = static_cast<std::uint8_t>(c - '0');
  }

  for (unsigned c = 'a'; c <= 'z'; ++c) {
    t[c] = static_cast<std::uint8_t>(c - 'a' + 10);
    t[c - 'a' + 'A'] = static_cast<std::uint8_t>(c - 'a' + 10);
  }

  return t;
}();

template <typename U>
struct BaseLimits {
  std::array<U, 37> cutoff{};
  std::array<std::uint8_t, 37> cutlim{};
};

template <typename U>
consteval BaseLimits<U> make_limits(U limit) noexcept {
  BaseLimits<U> res{};
  for (unsigned b = 2; b <= 36; ++b) {
    res.cutoff[b] = limit / b;
    res.cutlim[b] = static_cast<std::uint8_t>(limit % b);
  }

  return res;
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr bool is_8_digits(
    std::uint64_t val) noexcept {
  return (((val & (val + 0x0606'0606'0606'0606ul)) & 0xF0F0'F0F0'F0F0'F0F0ul) ==
          0x3030'3030'3030'3030ul);
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint32_t parse_8_digits(
    std::uint64_t val) noexcept {
  val -= 0x3030'3030'3030'3030ul;
  val = ((val & 0x00FF'00FF'00FF'00FFul) * 10) + ((val >> 8) & 0x00FF'00FF'00FF'00FFul);
  val = ((val & 0x0000'FFFF'0000'FFFFul) * 100) + ((val >> 16) & 0x0000'FFFF'0000'FFFFul);
  return static_cast<std::uint32_t>((val & 0xFFFF'FFFFul) * 10000 + (val >> 32));
}

template <typename T>
[[nodiscard, gnu::always_inline]] constexpr T finish_result(bool overflow, bool neg,
                                                            std::make_unsigned_t<T> acc) noexcept {
  using U = std::make_unsigned_t<T>;
  if (overflow) [[unlikely]] {
    if constexpr (std::is_signed_v<T>) {
      return neg ? std::numeric_limits<T>::min() : std::numeric_limits<T>::max();
    } else {
      return std::numeric_limits<T>::max();
    }
  }

  return static_cast<T>(neg ? U{0} - acc : acc);
}

template <typename U>
void scan_decimal(const char*& s, U limit, U cutoff, std::uint8_t cutlim, U& acc, bool& any_digits,
                  bool& overflow) noexcept {
  if constexpr (sizeof(U) >= 8) {
    const U chunk_limit = limit / 100'000'000;
    while (acc < chunk_limit && (reinterpret_cast<std::uintptr_t>(s) & 4095) <= 4088) {
      const auto raw = string::load<std::uint64_t>(s);
      if (!is_8_digits(raw)) {
        break;
      }

      acc = acc * 100'000'000 + parse_8_digits(raw);
      any_digits = true;
      s += 8;
    }
  }

  while (true) {
    const auto d = static_cast<unsigned>(static_cast<unsigned char>(*s)) - '0';
    if (d >= 10) {
      return;
    }

    any_digits = true;
    if (acc > cutoff || (acc == cutoff && d > cutlim)) [[unlikely]] {
      overflow = true;
      do {
        ++s;
      } while (static_cast<unsigned>(static_cast<unsigned char>(*s)) - '0' < 10);

      return;
    }

    acc = acc * 10 + d;
    ++s;
  }
}

template <typename U>
void scan_hex(const char*& s, U limit, U& acc, bool& any_digits, bool& overflow) noexcept {
  const U cutoff = limit >> 4;
  const unsigned cutlim = static_cast<unsigned>(limit & 0xFu);

  while (true) {
    const unsigned val = kDigitLut[static_cast<unsigned char>(*s)];
    if (val >= 16) {
      return;
    }

    any_digits = true;
    if (acc > cutoff || (acc == cutoff && val > cutlim)) [[unlikely]] {
      overflow = true;
      do {
        ++s;
      } while (kDigitLut[static_cast<unsigned char>(*s)] < 16u);

      return;
    }

    acc = (acc << 4) | val;
    ++s;
  }
}

template <typename U>
void scan_radix(const char*& s, unsigned ubase, U cutoff, std::uint8_t cutlim, U& acc,
                bool& any_digits, bool& overflow) noexcept {
  while (true) {
    const unsigned val = kDigitLut[static_cast<unsigned char>(*s)];
    if (val >= ubase) {
      return;
    }

    any_digits = true;
    if (acc > cutoff || (acc == cutoff && val > cutlim)) [[unlikely]] {
      overflow = true;
      do {
        ++s;
      } while (kDigitLut[static_cast<unsigned char>(*s)] < ubase);

      return;
    }

    acc = acc * ubase + val;
    ++s;
  }
}

template <typename T>
constexpr T strtoX(const char* __restrict nptr, char** __restrict endptr, int base) noexcept {
  if (base != 0 && (base < 2 || base > 36)) [[unlikely]] {
    if (endptr) {
      *endptr = const_cast<char*>(nptr);
    }

    return 0;
  }

  using U = std::make_unsigned_t<T>;
  constexpr bool kSigned = std::is_signed_v<T>;
  constexpr U kPosLimit = static_cast<U>(std::numeric_limits<T>::max());
  constexpr U kNegLimit = kSigned ? (kPosLimit + 1) : kPosLimit;
  static constexpr auto kPosTables = make_limits<U>(kPosLimit);
  static constexpr auto kNegTables = make_limits<U>(kNegLimit);

  const char* s = nptr;
  while (isspace(static_cast<unsigned char>(*s))) {
    ++s;
  }

  bool neg = false;
  if (*s == '-') {
    neg = true;
    ++s;
  } else if (*s == '+') {
    ++s;
  }

  if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 0x20) == 'x') {
    if (kDigitLut[static_cast<unsigned char>(s[2])] < 16) {
      base = 16;
      s += 2;
    } else if (base == 0) {
      base = 8;
    }
  } else if (base == 2 && s[0] == '0' && (s[1] | 0x20) == 'b') {
    if (kDigitLut[static_cast<unsigned char>(s[2])] < 2) {
      s += 2;
    }
  } else if (base == 0) {
    base = (*s == '0') ? 8 : 10;
  }

  const bool use_neg = kSigned && neg;
  const U limit = use_neg ? kNegLimit : kPosLimit;
  const auto& tables = use_neg ? kNegTables : kPosTables;
  const U cutoff = tables.cutoff[static_cast<std::size_t>(base)];
  const std::uint8_t cutlim = tables.cutlim[static_cast<std::size_t>(base)];

  U acc = 0;
  bool any_digits = false;
  bool overflow = false;

  if (base == 10) {
    scan_decimal<U>(s, limit, cutoff, cutlim, acc, any_digits, overflow);
  } else if (base == 16) {
    scan_hex<U>(s, limit, acc, any_digits, overflow);
  } else {
    scan_radix<U>(s, static_cast<unsigned>(base), cutoff, cutlim, acc, any_digits, overflow);
  }

  if (!any_digits) [[unlikely]] {
    if (endptr) {
      *endptr = const_cast<char*>(nptr);
    }

    return 0;
  }

  if (endptr) {
    *endptr = const_cast<char*>(s);
  }

  return finish_result<T>(overflow, neg, acc);
}

}  // namespace

long strtol(const char* __restrict nptr, char** __restrict endptr, int base) noexcept {
  return strtoX<long>(nptr, endptr, base);
}

long long strtoll(const char* __restrict nptr, char** __restrict endptr, int base) noexcept {
  return strtoX<long long>(nptr, endptr, base);
}

unsigned long strtoul(const char* __restrict nptr, char** __restrict endptr, int base) noexcept {
  return strtoX<unsigned long>(nptr, endptr, base);
}

unsigned long long strtoull(const char* __restrict nptr, char** __restrict endptr,
                            int base) noexcept {
  return strtoX<unsigned long long>(nptr, endptr, base);
}
}  // namespace KLIB_NAMESPACE
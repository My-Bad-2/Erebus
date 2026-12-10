#pragma once

#include <climits>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string_view>
#include <type_traits>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
struct FormatSpec {
  int width = 0;
  int precision = -1;
  int base = 10;
  char fill = ' ';
  char align = '\0';
  char sign = '-';
  bool uppercase = false;
  bool alt_form = false;
  bool zero_pad = false;
  std::string_view custom{};
};

namespace detail {
inline constexpr std::string_view DIGIT_PAIRS =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

template <typename Sink>
constexpr void write_pad(Sink& sink, const int count, const char c) noexcept {
  if (count <= 0) {
    return;
  }

  if constexpr (requires { sink.append_fill(std::size_t{}, c); }) {
    sink.append_fill(static_cast<std::size_t>(count), c);
  } else {
    for (int i = 0; i < count; ++i) {
      sink.push(c);
    }
  }
}

struct Padding {
  int left = 0;
  int right = 0;
};

[[nodiscard]] constexpr Padding split_padding(const int len, const int width,
                                              const char align) noexcept {
  const int pad = width > len ? width - len : 0;
  switch (align) {
    case '<':
      return {0, pad};
    case '^':
      return {pad / 2, pad - pad / 2};
    default:
      return {pad, 0};
  }
}
}  // namespace detail

template <typename T>
concept HasFormatAs = requires(const T& t) {
  { format_as(t) };
};

template <typename T>
concept AnyIntegral = std::is_integral_v<T> || requires(T a, T b) {
  { a + b } -> std::same_as<T>;
  { a % b } -> std::same_as<T>;
  { ~a } -> std::same_as<T>;
  requires !std::is_pointer_v<T>;
  requires !std::is_floating_point_v<T>;
};

template <typename T>
struct formatter {
  template <typename Sink>
  static constexpr void format(Sink& buf, const T&, const FormatSpec&) noexcept {
    buf.append("[?unsupported?]");
  }
};

template <>
struct formatter<std::string_view> {
  template <typename Sink>
  static constexpr void format(Sink& buf, std::string_view val, const FormatSpec& spec) noexcept {
    if (spec.width == 0 && spec.precision < 0) [[likely]] {
      buf.append(val);
      return;
    }

    if (spec.precision >= 0 && static_cast<std::size_t>(spec.precision) < val.length()) {
      val = val.substr(0, static_cast<std::size_t>(spec.precision));
    }

    const int len =
        val.length() > static_cast<std::size_t>(INT_MAX) ? INT_MAX : static_cast<int>(val.length());
    const auto [left, right] =
        detail::split_padding(len, spec.width, spec.align != '\0' ? spec.align : '<');

    detail::write_pad(buf, left, spec.fill);
    buf.append(val);
    detail::write_pad(buf, right, spec.fill);
  }
};

template <>
struct formatter<const char*> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const char* val, const FormatSpec& spec) noexcept {
    formatter<std::string_view>::format(buf, val ? std::string_view(val) : "(null)", spec);
  }
};

template <>
struct formatter<char*> : formatter<const char*> {};

template <>
struct formatter<char> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const char val, const FormatSpec& spec) noexcept {
    formatter<std::string_view>::format(buf, std::string_view(&val, 1), spec);
  }
};

template <>
struct formatter<bool> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const bool val, const FormatSpec& spec) noexcept {
    formatter<std::string_view>::format(buf, val ? "true" : "false", spec);
  }
};

template <AnyIntegral T>
struct formatter<T> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const T val, const FormatSpec& spec) noexcept {
    constexpr bool is_signed_type = T(-1) < T(0);

    const bool is_neg = is_signed_type && val < T(0);
    char sign_char = '\0';
    if (is_neg) {
      sign_char = '-';
    } else if (spec.sign == '+' || spec.sign == ' ') {
      sign_char = spec.sign;
    }

    // Binary is the longest form: one digit per bit.
    char digits[sizeof(T) * CHAR_BIT];
    char* const digits_end = digits + sizeof(digits);
    char* ptr = digits_end;
    const char* const hex_digits = spec.uppercase ? "0123456789ABCDEF" : "0123456789abcdef";

    if constexpr (sizeof(T) <= sizeof(std::uint64_t)) {
      std::uint64_t uval = is_neg ? std::uint64_t{0} - static_cast<std::uint64_t>(val)
                                  : static_cast<std::uint64_t>(val);

      if (spec.base == 10) {
        const auto write_pair = [](char*& p, const std::uint32_t pair) constexpr noexcept {
          p -= 2;
          p[0] = detail::DIGIT_PAIRS[pair];
          p[1] = detail::DIGIT_PAIRS[pair + 1];
        };

        // Process values > 2^32 in 8-digit (10^8) chunks so the inner loop uses 32-bit math.
        while (uval > 0xFFFFFFFF) {
          std::uint32_t chunk = static_cast<std::uint32_t>(uval % 100'000'000u);
          uval /= 100'000'000u;
          for (int k = 0; k < 4; ++k) {
            const std::uint32_t pair = (chunk % 100u) * 2u;
            chunk /= 100u;
            write_pair(ptr, pair);
          }
        }

        std::uint32_t v32 = static_cast<std::uint32_t>(uval);
        while (v32 >= 100) {
          const std::uint32_t pair = (v32 % 100u) * 2u;
          v32 /= 100u;
          write_pair(ptr, pair);
        }

        if (v32 >= 10u) {
          write_pair(ptr, v32 * 2u);
        } else {
          *--ptr = static_cast<char>('0' + v32);
        }
      } else if (spec.base == 16) {
        do {
          *--ptr = hex_digits[uval & 0xFu];
          uval >>= 4;
        } while (uval != 0);
      } else {
        const int shift = spec.base == 8 ? 3 : 1;
        const std::uint64_t mask = (std::uint64_t{1} << shift) - 1;
        do {
          *--ptr = hex_digits[uval & mask];
          uval >>= shift;
        } while (uval != 0);
      }
    } else {
      using UWide = std::make_unsigned_t<T>;
      UWide uval = is_neg ? UWide{0} - static_cast<UWide>(val) : static_cast<UWide>(val);
      if (spec.base == 16 || spec.base == 8 || spec.base == 2) {
        const int shift = spec.base == 16 ? 4 : spec.base == 8 ? 3 : 1;
        const std::size_t mask = (std::size_t{1} << shift) - 1;
        do {
          *--ptr = hex_digits[static_cast<std::size_t>(uval) & mask];
          uval >>= shift;
        } while (uval != 0);
      } else {
        do {
          const auto digit = static_cast<int>(uval % static_cast<unsigned>(spec.base));
          *--ptr = hex_digits[digit];
          uval /= static_cast<unsigned>(spec.base);
        } while (uval != 0);
      }
    }

    const std::size_t num_len_sz = static_cast<std::size_t>(digits_end - ptr);
    if (spec.width == 0 && spec.precision < 0 && !spec.alt_form) [[likely]] {
      if (sign_char != '\0') {
        buf.push(sign_char);
      }

      buf.append(std::string_view(ptr, num_len_sz));
      return;
    }

    const int num_len = static_cast<int>(num_len_sz);
    int zeros = spec.precision > num_len ? spec.precision - num_len : 0;

    std::string_view prefix;
    if (spec.alt_form && val != T(0)) {
      if (spec.base == 16) {
        prefix = spec.uppercase ? "0X" : "0x";
      } else if (spec.base == 2) {
        prefix = spec.uppercase ? "0B" : "0b";
      } else if (spec.base == 8) {
        prefix = "0";
      }
    }

    const int payload_len =
        (sign_char != '\0' ? 1 : 0) + static_cast<int>(prefix.length()) + zeros + num_len;
    const char align = spec.align != '\0' ? spec.align : '>';

    detail::Padding pad{};
    if (spec.zero_pad) {
      // Zero padding goes between the sign or prefix and the digits.
      zeros += spec.width > payload_len ? spec.width - payload_len : 0;
    } else {
      pad = detail::split_padding(payload_len, spec.width, align);
    }

    detail::write_pad(buf, pad.left, spec.fill);
    if (sign_char != '\0') {
      buf.push(sign_char);
    }

    buf.append(prefix);
    detail::write_pad(buf, zeros, '0');
    buf.append(std::string_view(ptr, num_len_sz));
    detail::write_pad(buf, pad.right, spec.fill);
  }
};

template <typename T>
  requires std::is_enum_v<T> && (!HasFormatAs<T>)
struct formatter<T> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const T val, const FormatSpec& spec) noexcept {
    formatter<std::underlying_type_t<T>>::format(buf, static_cast<std::underlying_type_t<T>>(val),
                                                 spec);
  }
};

template <>
struct formatter<const void*> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const void* ptr, FormatSpec spec) noexcept {
    if (ptr == nullptr) {
      if (spec.zero_pad) {
        spec.fill = ' ';
        spec.zero_pad = false;
      }

      formatter<std::string_view>::format(buf, "(nil)", spec);
      return;
    }

    spec.base = 16;
    spec.alt_form = true;
    formatter<std::uintptr_t>::format(buf, reinterpret_cast<std::uintptr_t>(ptr), spec);
  }
};

template <>
struct formatter<void*> : formatter<const void*> {};

namespace detail {
template <typename T>
inline constexpr bool is_byte_span = false;

template <typename B, std::size_t Extent>
  requires std::same_as<std::remove_const_t<B>, std::byte>
inline constexpr bool is_byte_span<std::span<B, Extent>> = true;
}  // namespace detail

template <typename T>
  requires detail::is_byte_span<T> && (!HasFormatAs<T>)
struct formatter<T> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const std::span<const std::byte> dump,
                               const FormatSpec& spec) noexcept {
    const char* const hex = spec.uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char scratch[64];
    std::size_t n = 0;
    scratch[n++] = '[';
    for (std::size_t i = 0; i < dump.size(); ++i) {
      if (n + 4 > sizeof(scratch)) {
        buf.append(std::string_view(scratch, n));
        n = 0;
      }

      if (i != 0) {
        scratch[n++] = ' ';
      }

      const auto val = static_cast<std::uint8_t>(dump[i]);
      scratch[n++] = hex[val >> 4];
      scratch[n++] = hex[val & 0x0F];
    }

    scratch[n++] = ']';
    buf.append(std::string_view(scratch, n));
  }
};

template <typename T>
struct dynamic_width_wrapper {
  const T& value;
  int width;
};

template <typename T>
constexpr dynamic_width_wrapper<T> dyn(const T& val [[clang::lifetimebound]],
                                       const int width) noexcept {
  return {val, width};
}

template <typename T>
struct formatter<dynamic_width_wrapper<T>> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const dynamic_width_wrapper<T>& wrap,
                               FormatSpec spec) noexcept {
    spec.width = wrap.width;
    formatter<std::decay_t<T>>::format(buf, wrap.value, spec);
  }
};

namespace color {
enum class fg : std::uint8_t {
  none = 0,
  black = 30,
  red = 31,
  green = 32,
  yellow = 33,
  blue = 34,
  magenta = 35,
  cyan = 36,
  white = 37,
  reset = 39
};

enum class bg : std::uint8_t {
  none = 0,
  black = 40,
  red = 41,
  green = 42,
  yellow = 43,
  blue = 44,
  magenta = 45,
  cyan = 46,
  white = 47,
  reset = 49
};

enum class style : std::uint8_t {
  none = 0,
  bold = 1,
  dim = 2,
  italic = 3,
  underline = 4,
  blink = 5
};
}  // namespace color

template <typename T>
struct ansi_wrapper {
  const T& value;
  color::fg f;
  color::bg b;
  color::style s;
};

template <typename T>
constexpr ansi_wrapper<T> styled(const T& val [[clang::lifetimebound]], const color::fg f,
                                 const color::bg b = color::bg::none,
                                 const color::style s = color::style::none) noexcept {
  return {val, f, b, s};
}

template <typename T>
struct formatter<ansi_wrapper<T>> {
  template <typename Sink>
  static constexpr void format(Sink& sink, const ansi_wrapper<T>& wrap,
                               const FormatSpec& spec) noexcept {
    if (wrap.f == color::fg::none && wrap.b == color::bg::none && wrap.s == color::style::none) {
      formatter<std::decay_t<T>>::format(sink, wrap.value, spec);
      return;
    }

    char prefix[24];
    std::size_t n = 0;
    prefix[n++] = '\x1b';
    prefix[n++] = '[';
    bool first = true;
    const auto code = [&prefix, &n, &first](const std::uint8_t value) {
      if (value == 0) {
        return;
      }

      if (!first) {
        prefix[n++] = ';';
      }

      if (value >= 10) {
        prefix[n++] = detail::DIGIT_PAIRS[static_cast<std::size_t>(value) * 2u];
        prefix[n++] = detail::DIGIT_PAIRS[static_cast<std::size_t>(value) * 2u + 1u];
      } else {
        prefix[n++] = static_cast<char>('0' + value);
      }

      first = false;
    };

    code(static_cast<std::uint8_t>(wrap.s));
    code(static_cast<std::uint8_t>(wrap.f));
    code(static_cast<std::uint8_t>(wrap.b));
    prefix[n++] = 'm';
    sink.append(std::string_view(prefix, n));

    formatter<std::decay_t<T>>::format(sink, wrap.value, spec);
    sink.append("\x1b[0m");
  }
};

template <typename T>
concept IterableRange = requires(const T& t) {
  std::begin(t);
  std::end(t);
} && !std::is_convertible_v<T, std::string_view> && !detail::is_byte_span<T> && !HasFormatAs<T>;

template <IterableRange R>
struct formatter<R> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const R& range, const FormatSpec& spec) noexcept {
    buf.push('[');
    bool first = true;
    for (const auto& item : range) {
      if (!first) {
        buf.append(", ");
      }

      formatter<std::decay_t<decltype(item)>>::format(buf, item, spec);
      first = false;
    }

    buf.push(']');
  }
};

template <HasFormatAs T>
struct formatter<T> {
  template <typename Sink>
  static constexpr void format(Sink& buf, const T& val, const FormatSpec& spec) noexcept {
    const auto forwarded = format_as(val);
    formatter<std::decay_t<decltype(forwarded)>>::format(buf, forwarded, spec);
  }
};
}  // namespace KLIB_NAMESPACE

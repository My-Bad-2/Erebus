module;

#include <macros/compiler.h>

export module erebus.format:fixed_point;

import std;
export import :formatters;

export namespace KLIB_NAMESPACE {
template <std::uint64_t Scale, std::integral T>
struct FixedPoint {
  static_assert(Scale > 0, "Scale cannot be zero");
  static_assert(!std::same_as<T, bool> && sizeof(T) <= sizeof(std::uint64_t),
                "FixedPoint holds integers of up to 64 bits");
  T value;

  constexpr explicit FixedPoint(T v) noexcept : value(v) {}
};

template <std::uint64_t Scale, std::integral T>
[[nodiscard]] constexpr FixedPoint<Scale, T> fixed(T val) noexcept {
  return FixedPoint<Scale, T>{val};
}

namespace detail {
// Decimals needed to show every step of 1 / scale: as many as scale - 1 has digits.
consteval int default_precision(std::uint64_t scale) {
  int p = 0;
  for (std::uint64_t s = scale - 1; s > 0; s /= 10) {
    ++p;
  }

  return p == 0 ? 1 : p;
}
}  // namespace detail

template <std::uint64_t Scale, std::integral T>
struct formatter<FixedPoint<Scale, T>> {
  template <typename Sink>
  static constexpr void format(Sink& sink, const FixedPoint<Scale, T>& fx,
                               const FormatSpec& spec) noexcept {
    // Work on the magnitude in the unsigned type, where even the most negative value has one.
    using U = std::make_unsigned_t<T>;
    bool is_neg = false;
    auto magnitude = static_cast<U>(fx.value);
    if constexpr (std::is_signed_v<T>) {
      if (fx.value < 0) {
        is_neg = true;
        magnitude = static_cast<U>(U{0} - magnitude);
      }
    }

    std::uint64_t int_part = static_cast<std::uint64_t>(magnitude) / Scale;
    std::uint64_t rem = static_cast<std::uint64_t>(magnitude) % Scale;

    int prec = spec.precision < 0 ? detail::default_precision(Scale) : spec.precision;
    if (prec <= 18) {
      std::uint64_t mult = 1;
      for (int i = 0; i < prec; ++i) {
        mult *= 10;
      }

      // Round half up: (rem * 10^prec + Scale / 2) / Scale, in 128 bits since rem * 10^prec does
      // not fit in 64 for large scales. Rounding up can carry into the integer part.
      auto frac_part = static_cast<std::uint64_t>(
          (static_cast<unsigned __int128>(rem) * mult + Scale / 2) / Scale);
      if (frac_part >= mult) {
        ++int_part;
        frac_part -= mult;
      }

      // -0.0001 shown with two decimals is just 0.00.
      char sign_char = '\0';
      if (is_neg && (int_part != 0 || frac_part != 0)) {
        sign_char = '-';
      } else if (spec.sign == '+' || spec.sign == ' ') {
        sign_char = spec.sign;
      }

      char text[1 + 20 + 1 + 18];
      char* ptr = text + sizeof(text);

      for (int i = 0; i < prec; ++i) {
        *--ptr = static_cast<char>('0' + frac_part % 10);
        frac_part /= 10;
      }

      if (prec > 0) {
        *--ptr = '.';
      }

      do {
        *--ptr = static_cast<char>('0' + int_part % 10);
        int_part /= 10;
      } while (int_part != 0);

      auto digits_len = static_cast<int>(text + sizeof(text) - ptr);
      int len = digits_len + (sign_char != '\0' ? 1 : 0);
      char align = spec.align != '\0' ? spec.align : '>';

      // As for integers, zero padding goes between the sign and the digits.
      int zeros = 0;
      detail::Padding pad{};
      if (spec.zero_pad) {
        zeros = spec.width > len ? spec.width - len : 0;
      } else {
        pad = detail::split_padding(len, spec.width, align);
      }

      detail::write_pad(sink, pad.left, spec.fill);
      if (sign_char != '\0') {
        sink.push(sign_char);
      }

      detail::write_pad(sink, zeros, '0');
      sink.append(std::string_view(ptr, static_cast<std::size_t>(digits_len)));
      detail::write_pad(sink, pad.right, spec.fill);
      return;
    }

    // Precision > 18: exact two-pass O(1)-space long division with half-up rounding.
    unsigned __int128 cur_rem = rem;
    int last_non_nine = -1;
    bool any_nonzero_frac = false;
    for (int i = 0; i < prec; ++i) {
      unsigned __int128 scaled = cur_rem * 10;
      auto d = static_cast<int>(scaled / Scale);
      cur_rem = scaled % Scale;
      if (d < 9) {
        last_non_nine = i;
      }
      if (d != 0) {
        any_nonzero_frac = true;
      }
    }

    bool round_up = (cur_rem * 2) >= Scale;
    if (round_up) {
      if (last_non_nine < 0) {
        ++int_part;
        any_nonzero_frac = false;
      } else {
        any_nonzero_frac = true;
      }
    }

    char sign_char = '\0';
    if (is_neg && (int_part != 0 || any_nonzero_frac)) {
      sign_char = '-';
    } else if (spec.sign == '+' || spec.sign == ' ') {
      sign_char = spec.sign;
    }

    char int_buf[20];
    char* int_ptr = int_buf + sizeof(int_buf);
    do {
      *--int_ptr = static_cast<char>('0' + int_part % 10);
      int_part /= 10;
    } while (int_part != 0);

    auto int_digits = static_cast<int>(int_buf + sizeof(int_buf) - int_ptr);
    std::int64_t len64 =
        static_cast<std::int64_t>(int_digits) + 1 + prec + (sign_char != '\0' ? 1 : 0);
    int len =
        len64 > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : int(len64);
    char align = spec.align != '\0' ? spec.align : '>';

    int zeros = 0;
    detail::Padding pad{};
    if (spec.zero_pad) {
      zeros = spec.width > len ? spec.width - len : 0;
    } else {
      pad = detail::split_padding(len, spec.width, align);
    }

    detail::write_pad(sink, pad.left, spec.fill);
    if (sign_char != '\0') {
      sink.push(sign_char);
    }

    detail::write_pad(sink, zeros, '0');
    sink.append(std::string_view(int_ptr, static_cast<std::size_t>(int_digits)));
    sink.push('.');

    cur_rem = rem;
    for (int i = 0; i < prec; ++i) {
      unsigned __int128 scaled = cur_rem * 10;
      auto d = static_cast<int>(scaled / Scale);
      cur_rem = scaled % Scale;
      if (round_up) {
        if (last_non_nine < 0 || i > last_non_nine) {
          d = 0;
        } else if (i == last_non_nine) {
          ++d;
        }
      }
      sink.push(static_cast<char>('0' + d));
    }

    detail::write_pad(sink, pad.right, spec.fill);
  }
};
}  // namespace KLIB_NAMESPACE

#pragma once

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
class Duration {
  std::int64_t m_ns{0};

 public:
  constexpr Duration() noexcept = default;
  constexpr explicit Duration(std::int64_t nanoseconds) noexcept : m_ns(nanoseconds) {}

  [[nodiscard]] static constexpr Duration nanoseconds(std::int64_t n) noexcept {
    return Duration(n);
  }

  [[nodiscard]] static constexpr Duration microseconds(std::int64_t us) noexcept {
    return Duration{us * 1'000ll};
  }

  [[nodiscard]] static constexpr Duration milliseconds(std::int64_t ms) noexcept {
    return Duration{ms * 1'000'000ll};
  }

  [[nodiscard]] static constexpr Duration seconds(std::int64_t s) noexcept {
    return Duration{s * 1'000'000'000ll};
  }

  [[nodiscard]] constexpr std::int64_t count() const noexcept { return m_ns; }
  [[nodiscard]] constexpr std::int64_t to_ns() const noexcept { return m_ns; }

  [[nodiscard]] constexpr std::int64_t to_us() const noexcept { return m_ns / 1'000LL; }
  [[nodiscard]] constexpr std::int64_t to_ms() const noexcept { return m_ns / 1'000'000LL; }
  [[nodiscard]] constexpr std::int64_t to_secs() const noexcept { return m_ns / 1'000'000'000LL; }

  constexpr Duration operator+() const noexcept { return *this; }
  constexpr Duration operator-() const noexcept { return Duration{-m_ns}; }

  constexpr Duration operator+(Duration rhs) const noexcept { return Duration{m_ns + rhs.m_ns}; }
  constexpr Duration operator-(Duration rhs) const noexcept { return Duration{m_ns - rhs.m_ns}; }

  template <std::integral Rep>
    requires(!std::same_as<Rep, bool>)
  constexpr Duration operator*(Rep factor) const noexcept {
    return Duration{m_ns * static_cast<std::int64_t>(factor)};
  }

  template <std::integral Rep>
    requires(!std::same_as<Rep, bool>)
  constexpr Duration operator/(Rep divisor) const noexcept {
    return Duration{m_ns / static_cast<std::int64_t>(divisor)};
  }

  constexpr Duration& operator+=(Duration rhs) noexcept {
    m_ns += rhs.m_ns;
    return *this;
  }

  constexpr Duration& operator-=(Duration rhs) noexcept {
    m_ns -= rhs.m_ns;
    return *this;
  }

  constexpr auto operator<=>(const Duration&) const noexcept = default;
};

class TimePoint {
  std::uint64_t m_ns_since_boot{0};

 public:
  constexpr TimePoint() noexcept = default;
  constexpr explicit TimePoint(std::uint64_t ns_since_boot) noexcept
      : m_ns_since_boot(ns_since_boot) {}

  [[nodiscard]] constexpr std::uint64_t raw_ns() const noexcept { return m_ns_since_boot; }

  [[nodiscard]] constexpr Duration time_since_epoch() const noexcept {
    return Duration{static_cast<std::int64_t>(m_ns_since_boot)};
  }

  [[nodiscard]] constexpr TimePoint saturating_add(Duration d) const noexcept {
    const std::int64_t ns = d.to_ns();
    if (ns <= 0) {
      const std::uint64_t sub = static_cast<std::uint64_t>(0) - static_cast<std::uint64_t>(ns);
      return TimePoint{m_ns_since_boot > sub ? m_ns_since_boot - sub : 0};
    }

    const std::uint64_t add = static_cast<std::uint64_t>(ns);
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    return TimePoint{add > kMax - m_ns_since_boot ? kMax : m_ns_since_boot + add};
  }

  constexpr TimePoint operator+(Duration d) const noexcept {
    return TimePoint{m_ns_since_boot + static_cast<std::uint64_t>(d.to_ns())};
  }

  constexpr TimePoint operator-(Duration d) const noexcept {
    return TimePoint{m_ns_since_boot - static_cast<std::uint64_t>(d.to_ns())};
  }

  constexpr Duration operator-(TimePoint rhs) const noexcept {
    return Duration{static_cast<std::int64_t>(m_ns_since_boot - rhs.m_ns_since_boot)};
  }

  constexpr TimePoint& operator+=(Duration d) noexcept {
    m_ns_since_boot += static_cast<std::uint64_t>(d.to_ns());
    return *this;
  }

  constexpr TimePoint& operator-=(Duration d) noexcept {
    m_ns_since_boot -= static_cast<std::uint64_t>(d.to_ns());
    return *this;
  }

  constexpr auto operator<=>(const TimePoint&) const noexcept = default;
};

namespace literals {
[[nodiscard]] constexpr Duration operator""_ns(const unsigned long long n) noexcept {
  return Duration::nanoseconds(static_cast<std::int64_t>(n));
}

[[nodiscard]] constexpr Duration operator""_us(const unsigned long long us) noexcept {
  return Duration::microseconds(static_cast<std::int64_t>(us));
}

[[nodiscard]] constexpr Duration operator""_ms(const unsigned long long ms) noexcept {
  return Duration::milliseconds(static_cast<std::int64_t>(ms));
}

[[nodiscard]] constexpr Duration operator""_s(const unsigned long long s) noexcept {
  return Duration::seconds(static_cast<std::int64_t>(s));
}
}  // namespace literals
}  // namespace KLIB_NAMESPACE

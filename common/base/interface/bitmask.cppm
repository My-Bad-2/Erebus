module;

#include <macros/compiler.h>

export module erebus.base:bitmask;

import std;

export namespace erebus {
template <typename E>
struct enable_bitmask_ops : std::false_type {};

template <typename E>
concept BitmaskEnum = std::is_enum_v<E> && enable_bitmask_ops<E>::value;

// True if any bit in `mask` is set in `flags`.
template <BitmaskEnum E>
[[nodiscard]] constexpr bool has_flag(E flags, E mask) noexcept {
  return (std::to_underlying(flags) & std::to_underlying(mask)) != 0;
}

// True if every bit in `required` is set in `flags`.
template <BitmaskEnum E>
[[nodiscard]] constexpr bool has_all_flags(E flags, E required) noexcept {
  return (std::to_underlying(flags) & std::to_underlying(required)) == std::to_underlying(required);
}
}  // namespace erebus

export namespace KLIB_NAMESPACE {
using ::erebus::BitmaskEnum;
using ::erebus::has_all_flags;
using ::erebus::has_flag;
}  // namespace KLIB_NAMESPACE

// Unqualified lookup from any namespace (excluding class member lookups) reaches global scope.
export template <erebus::BitmaskEnum E>
[[nodiscard]] constexpr E operator|(E a, E b) noexcept {
  return static_cast<E>(std::to_underlying(a) | std::to_underlying(b));
}

export template <erebus::BitmaskEnum E>
[[nodiscard]] constexpr E operator&(E a, E b) noexcept {
  return static_cast<E>(std::to_underlying(a) & std::to_underlying(b));
}

export template <erebus::BitmaskEnum E>
[[nodiscard]] constexpr E operator^(E a, E b) noexcept {
  return static_cast<E>(std::to_underlying(a) ^ std::to_underlying(b));
}

export template <erebus::BitmaskEnum E>
[[nodiscard]] constexpr E operator~(E a) noexcept {
  return static_cast<E>(~std::to_underlying(a));
}

export template <erebus::BitmaskEnum E>
constexpr E& operator|=(E& a, E b) noexcept {
  return a = a | b;
}

export template <erebus::BitmaskEnum E>
constexpr E& operator&=(E& a, E b) noexcept {
  return a = a & b;
}

export template <erebus::BitmaskEnum E>
constexpr E& operator^=(E& a, E b) noexcept {
  return a = a ^ b;
}

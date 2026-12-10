#include <concepts>
#include <cstdint>
#include <type_traits>

#include "stdlib.h"

namespace KLIB_NAMESPACE {
namespace {

template <std::signed_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr T abs_impl(T x) noexcept {
  using U = std::make_unsigned_t<T>;
  return x < 0 ? static_cast<T>(U{0} - static_cast<U>(x)) : x;
}

template <typename DivStruct, std::signed_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr DivStruct div_impl(T numer,
                                                                           T denom) noexcept {
  return DivStruct{
      .quot = numer / denom,
      .rem = numer % denom,
  };
}
}  // namespace

int abs(int j) noexcept { return abs_impl(j); }
long labs(long j) noexcept { return abs_impl(j); }
long long llabs(long long j) noexcept { return abs_impl(j); }
std::intmax_t imaxabs(std::intmax_t j) noexcept { return abs_impl(j); }

div_t div(int numer, int denom) noexcept { return div_impl<div_t>(numer, denom); }
ldiv_t ldiv(long numer, long denom) noexcept { return div_impl<ldiv_t>(numer, denom); }
lldiv_t lldiv(long long numer, long long denom) noexcept { return div_impl<lldiv_t>(numer, denom); }
imaxdiv_t imaxdiv(std::intmax_t numer, std::intmax_t denom) noexcept {
  return div_impl<imaxdiv_t>(numer, denom);
}
}  // namespace KLIB_NAMESPACE
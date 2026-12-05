#pragma once

#include <cstddef>
#include <string_view>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE::internal {
template <std::size_t N>
struct kstring {
  static_assert(N > 0, "kstring size must be > 0");
  char chars[N]{};

  consteval kstring(const char (&str)[N]) {
    for (std::size_t i = 0; i < N; ++i) {
      chars[i] = str[i];
    }
  }

  [[nodiscard]] constexpr std::string_view view() const noexcept { return {chars, N - 1}; }

  template <std::size_t M>
  consteval bool operator==(const kstring<M>& other) const noexcept {
    return this->view() == other.view();
  }
};

template <std::size_t N>
kstring(const char (&)[N]) -> kstring<N>;
}  // namespace KLIB_NAMESPACE::internal

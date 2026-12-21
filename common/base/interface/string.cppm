module;

#include <macros/compiler.h>

export module erebus.base:string;

import std;

export namespace KLIB_NAMESPACE::internal {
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

export namespace KLIB_NAMESPACE {
[[nodiscard]] constexpr std::string_view bounded_cstr(std::span<const char> buf) noexcept {
  std::size_t len = 0;
  while (len < buf.size() && buf[len] != '\0') {
    ++len;
  }

  return {buf.data(), len};
}
}  // namespace KLIB_NAMESPACE

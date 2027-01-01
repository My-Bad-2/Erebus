module;

#include <macros/compiler.h>

module erebus.crypto:internal_wipe;

import std;
import :bytes;

namespace KLIB_NAMESPACE::crypto::detail {
template <typename T>
[[gnu::always_inline]] inline void wipe_one(T& item) noexcept {
  if constexpr (requires { item.wipe(); }) {
    item.wipe();
  } else {
    secure_zero(item);
  }
}

template <typename Tuple, std::size_t... I>
[[gnu::always_inline]] inline void wipe_tuple(Tuple& items, std::index_sequence<I...>) noexcept {
  (wipe_one(std::get<I>(items)), ...);
}

// No lambdas inside ~WipeGuard so destructors stay valid inside [[gnu::target("...")]] fns.
template <typename... Ts>
class WipeGuard {
  std::tuple<Ts&...> m_items;

 public:
  [[gnu::always_inline]] explicit WipeGuard(Ts&... items) noexcept : m_items{items...} {}

  [[gnu::always_inline]] ~WipeGuard() noexcept {
    wipe_tuple(m_items, std::index_sequence_for<Ts...>{});
  }

  WipeGuard(const WipeGuard&) = delete;
  WipeGuard& operator=(const WipeGuard&) = delete;
};

template <typename... Ts>
WipeGuard(Ts&...) -> WipeGuard<Ts...>;
}  // namespace KLIB_NAMESPACE::crypto::detail

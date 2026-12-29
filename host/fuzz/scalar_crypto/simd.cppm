module;

#include <macros/compiler.h>

export module erebus.simd;

import std;

// Host differential shim: forces common/crypto (klib namespace) onto its pure scalar backends.
export namespace KLIB_NAMESPACE::simd {
template <std::size_t Width, typename SimdFn, typename ScalarFn>
[[gnu::always_inline]] decltype(auto) dispatch(SimdFn&&, ScalarFn&& scalar_fn) noexcept {
  return std::forward<ScalarFn>(scalar_fn)();
}
}  // namespace KLIB_NAMESPACE::simd

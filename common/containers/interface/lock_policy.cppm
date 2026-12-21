module;

#include <macros/compiler.h>

export module erebus.containers:lock_policy;

import std;

export namespace KLIB_NAMESPACE {
struct NoLock {
  struct Guard {
    constexpr explicit Guard(NoLock&) noexcept {}
  };

  using ReadGuard = Guard;
  using WriteGuard = Guard;
};

template <typename L>
concept RwLockPolicy = requires(L& lock) {
  typename L::ReadGuard;
  typename L::WriteGuard;
  requires std::constructible_from<typename L::ReadGuard, L&>;
  requires std::constructible_from<typename L::WriteGuard, L&>;
};

static_assert(RwLockPolicy<NoLock>);
}  // namespace KLIB_NAMESPACE
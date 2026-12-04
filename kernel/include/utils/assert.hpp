#pragma once

#include <source_location>

namespace kernel::utils {
[[noreturn, gnu::cold, gnu::noinline]] void assertion_failed(
    const char* condition, std::source_location where = std::source_location::current()) noexcept;
}  // namespace kernel::utils

#ifdef NDEBUG
#define KASSERT(cond)          \
  do {                         \
    if constexpr (false) {     \
      static_cast<void>(cond); \
    }                          \
  } while (0)
#else
#define KASSERT(cond)                                                  \
  (__builtin_expect(static_cast<bool>(cond), 1) ? static_cast<void>(0) \
                                                : ::kernel::utils::assertion_failed(#cond))
#endif

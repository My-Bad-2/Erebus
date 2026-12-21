#pragma once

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

#pragma once

#ifdef __cplusplus

#define KLIB_BEGIN_DECLS \
  namespace klib {       \
  extern "C" {
#define KLIB_END_DECLS \
  }                    \
  }

#define KLIB_INLINE constexpr
#define KLIB_NOEXCEPT noexcept

#else

#define KLIB_BEGIN_DECLS
#define KLIB_END_DECLS
#define KLIB_INLINE static inline
#define KLIB_NOEXCEPT

#endif

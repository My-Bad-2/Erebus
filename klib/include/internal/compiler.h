#pragma once

#ifdef __cplusplus

#ifdef KLIB_USER
#define KLIB_NAMESPACE ulib
#else
#define KLIB_NAMESPACE klib
#endif

#define KLIB_BEGIN_DECLS     \
  namespace KLIB_NAMESPACE { \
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

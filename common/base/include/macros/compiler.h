#pragma once

#ifdef __cplusplus

#ifdef KLIB_USER
#define KLIB_NAMESPACE ulib
#else
#define KLIB_NAMESPACE klib
#endif

#define C_BEGIN_DECLS extern "C" {
#define C_END_DECLS }

#define KLIB_INLINE constexpr
#define KLIB_NOEXCEPT noexcept

#else

#define C_BEGIN_DECLS
#define C_END_DECLS
#define KLIB_INLINE static inline
#define KLIB_NOEXCEPT

#endif

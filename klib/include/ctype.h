#pragma once

#include "internal/compiler.h"

KLIB_BEGIN_DECLS

#ifdef __cplusplus
#define KLIB_TO_UINT(x) static_cast<unsigned>(x)
#else
#define KLIB_TO_UINT(x) ((unsigned)(x))
#endif

[[gnu::const, gnu::always_inline]] KLIB_INLINE int islower(const int c) KLIB_NOEXCEPT {
  return KLIB_TO_UINT(c) - 'a' < 26u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isupper(const int c) KLIB_NOEXCEPT {
  return KLIB_TO_UINT(c) - 'A' < 26u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isalpha(const int c) KLIB_NOEXCEPT {
  // Setting bit 5 folds upper case onto lower case.
  return (KLIB_TO_UINT(c) | 0x20u) - 'a' < 26u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isdigit(const int c) KLIB_NOEXCEPT {
  return KLIB_TO_UINT(c) - '0' < 10u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isalnum(const int c) KLIB_NOEXCEPT {
  return isalpha(c) || isdigit(c);
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isxdigit(const int c) KLIB_NOEXCEPT {
  return isdigit(c) || (KLIB_TO_UINT(c) | 0x20u) - 'a' < 6u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isspace(const int c) KLIB_NOEXCEPT {
  // ' ', and '\t' through '\r'.
  return c == ' ' || KLIB_TO_UINT(c) - '\t' < 5u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isblank(const int c) KLIB_NOEXCEPT {
  return c == ' ' || c == '\t';
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isprint(const int c) KLIB_NOEXCEPT {
  // ' ' through '~'.
  return KLIB_TO_UINT(c) - ' ' < 95u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int isgraph(const int c) KLIB_NOEXCEPT {
  // '!' through '~'.
  return KLIB_TO_UINT(c) - '!' < 94u;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int iscntrl(const int c) KLIB_NOEXCEPT {
  return KLIB_TO_UINT(c) < 0x20u || c == 0x7F;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int ispunct(const int c) KLIB_NOEXCEPT {
  return isgraph(c) && !isalnum(c);
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int tolower(const int c) KLIB_NOEXCEPT {
  return isupper(c) ? (c | 0x20) : c;
}

[[gnu::const, gnu::always_inline]] KLIB_INLINE int toupper(const int c) KLIB_NOEXCEPT {
  return islower(c) ? (c & ~0x20) : c;
}

#undef KLIB_TO_UINT

KLIB_END_DECLS

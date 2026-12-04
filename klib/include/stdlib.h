#pragma once

#include <stddef.h>
#include <stdint.h>

#include "internal/compiler.h"

KLIB_BEGIN_DECLS

typedef struct {
  int quot;
  int rem;
} div_t;

typedef struct {
  long quot;
  long rem;
} ldiv_t;

typedef struct {
  long long quot;
  long long rem;
} lldiv_t;

typedef struct {
  intmax_t quot;
  intmax_t rem;
} imaxdiv_t;

[[gnu::nonnull(1), gnu::pure]]
int atoi(const char* str) KLIB_NOEXCEPT;

[[gnu::nonnull(1), gnu::pure]]
long atol(const char* str) KLIB_NOEXCEPT;

[[gnu::nonnull(1), gnu::pure]]
long long atoll(const char* str) KLIB_NOEXCEPT;

[[gnu::nonnull(1)]]
long strtol(const char* __restrict str, char** __restrict endptr, int base) KLIB_NOEXCEPT;

[[gnu::nonnull(1)]]
long long strtoll(const char* __restrict str, char** __restrict endptr, int base) KLIB_NOEXCEPT;

[[gnu::nonnull(1)]]
unsigned long strtoul(const char* __restrict str, char** __restrict endptr, int base) KLIB_NOEXCEPT;

[[gnu::nonnull(1)]]
unsigned long long strtoull(const char* __restrict str, char** __restrict endptr,
                            int base) KLIB_NOEXCEPT;

[[gnu::nonnull(4)]]
void qsort(void* ptr, size_t count, size_t size,
           int (*comp)(const void*, const void*)) KLIB_NOEXCEPT;

[[gnu::nonnull(1, 5)]]
void* bsearch(const void* key, const void* ptr, size_t count, size_t size,
              int (*comp)(const void*, const void*)) KLIB_NOEXCEPT;

[[gnu::const]] int abs(int j) KLIB_NOEXCEPT;
[[gnu::const]] long labs(long j) KLIB_NOEXCEPT;
[[gnu::const]] long long llabs(long long j) KLIB_NOEXCEPT;
[[gnu::const]] intmax_t imaxabs(intmax_t j) KLIB_NOEXCEPT;

[[gnu::const]] div_t div(int numer, int denom) KLIB_NOEXCEPT;
[[gnu::const]] ldiv_t ldiv(long numer, long denom) KLIB_NOEXCEPT;
[[gnu::const]] lldiv_t lldiv(long long numer, long long denom) KLIB_NOEXCEPT;
[[gnu::const]] imaxdiv_t imaxdiv(intmax_t numer, intmax_t denom) KLIB_NOEXCEPT;

KLIB_END_DECLS

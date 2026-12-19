#pragma once

#include <stdint.h>

#include "internal/compiler.h"

C_BEGIN_DECLS

typedef struct {
  intmax_t quot;
  intmax_t rem;
} imaxdiv_t;

[[gnu::const]] intmax_t imaxabs(intmax_t j) KLIB_NOEXCEPT;
[[gnu::const]] imaxdiv_t imaxdiv(intmax_t numer, intmax_t denom) KLIB_NOEXCEPT;

C_END_DECLS
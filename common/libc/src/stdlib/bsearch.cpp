#include <macros/compiler.h>

#include <cstdlib>

import std;
import erebus.base;
import erebus.simd;

namespace {
namespace simd = KLIB_NAMESPACE::simd;
using Compare = int (*)(const void*, const void*);
}  // namespace

void* bsearch(const void* key, const void* ptr, std::size_t count, std::size_t size,
              Compare compar) noexcept {
  if (count == 0 || size == 0) [[unlikely]] {
    return nullptr;
  }

  const auto* base = static_cast<const char*>(ptr);
  std::size_t len = count;
  while (len > 1) {
    std::size_t half = len >> 1;
    const char* mid = base + half * size;
    std::size_t next_half = (len - half) >> 1;
    simd::prefetch_read(base + next_half * size);
    simd::prefetch_read(mid + next_half * size);

    base = compar(key, mid) >= 0 ? mid : base;
    len -= half;
  }

  return compar(key, base) == 0 ? const_cast<char*>(base) : nullptr;
}
extern "C" {}  // extern "C"

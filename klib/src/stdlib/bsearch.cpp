#include <cstddef>

#include "stdlib.h"

namespace KLIB_NAMESPACE {
namespace {
using cmp_func_t = int (*)(const void*, const void*);
}

void* bsearch(const void* key, const void* ptr, std::size_t count, std::size_t size,
              cmp_func_t compar) noexcept {
  if (count == 0 || size == 0) [[unlikely]] {
    return nullptr;
  }

  const char* base = static_cast<const char*>(ptr);

  const int c0 = compar(key, base);
  if (c0 <= 0) {
    return (c0 == 0) ? const_cast<char*>(base) : nullptr;
  }

  // Gallop: double the bound until it passes the key, which brackets the key between the last
  // two bounds in O(log i) comparisons for a key at index i.
  std::size_t prev = 0;
  std::size_t bound = 1;
  std::size_t right = count - 1;
  while (bound < count) {
    const int cmp = compar(key, base + bound * size);
    if (cmp == 0) {
      return const_cast<char*>(base + bound * size);
    }
    if (cmp < 0) {
      right = bound - 1;
      break;
    }
    prev = bound;
    if (bound > (count - 1) / 2) {
      break;
    }
    bound *= 2;
  }

  std::size_t left = prev + 1;

  while (left <= right) {
    std::size_t mid = left + (right - left) / 2;
    const char* mid_ptr = base + mid * size;

    int cmp_res = compar(key, mid_ptr);

    if (cmp_res == 0) {
      return const_cast<char*>(mid_ptr);
    }

    if (cmp_res > 0) {
      left = mid + 1;
    } else {
      if (mid == 0) {
        break;
      }

      right = mid - 1;
    }
  }

  return nullptr;
}
}  // namespace KLIB_NAMESPACE

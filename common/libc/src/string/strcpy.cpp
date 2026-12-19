#include <cstddef>
#include <cstdint>
#include <cstring>

#include "simd/simd.hpp"

namespace {
namespace simd = KLIB_NAMESPACE::simd;
// Copies up to `n` bytes, advancing `d` and `s`. Returns true if '\0' was copied.
[[nodiscard, gnu::always_inline]] bool copy_bytes_until_nul(std::uintptr_t& d, std::uintptr_t& s,
                                                            std::size_t n) noexcept {
  for (; n > 0; --n, ++s, ++d) {
    const char c = *reinterpret_cast<const char*>(s);
    *reinterpret_cast<char*>(d) = c;
    if (c == '\0') {
      return true;
    }
  }

  return false;
}

template <std::size_t W>
void strcpy_simd(std::uintptr_t d, std::uintptr_t s) noexcept {
  using S = simd::Simd<W>;

  while (true) {
    std::size_t safe = 4096 - (s & 4095);
    while (safe >= W) {
      const auto v = S::load(reinterpret_cast<const void*>(s));
      const auto nul = S::zero_mask(v);
      if (nul != 0) [[unlikely]] {
        if constexpr (simd::isa::kCurrent.avx512) {
          // `nul ^ (nul - 1)` (blsmsk) masks all bytes up to and including the first '\0'
          S::store_masked_at(d, 0, v, nul ^ (nul - 1));
        } else {
          memcpy(reinterpret_cast<void*>(d), reinterpret_cast<const void*>(s),
                 simd::first_set_bit(nul) + 1);
        }

        return;
      }

      S::store_at(d, 0, v);
      s += W;
      d += W;
      safe -= W;
    }

    if (copy_bytes_until_nul(d, s, safe)) {
      return;
    }
  }
}

void strcpy_scalar(std::uintptr_t d, std::uintptr_t s) noexcept {
  while (true) {
    std::size_t safe = 4096 - (s & 4095);

    while (safe >= 8) {
      const auto w = simd::load<std::uint64_t>(reinterpret_cast<const void*>(s));
      const auto nul = simd::has_zero_byte(w);
      if (nul != 0) [[unlikely]] {
        const std::size_t tail = (simd::first_set_bit(nul) / 8) + 1;
        memcpy(reinterpret_cast<void*>(d), reinterpret_cast<const void*>(s), tail);
        return;
      }

      simd::store<std::uint64_t>(reinterpret_cast<void*>(d), w);
      s += 8;
      d += 8;
      safe -= 8;
    }

    if (copy_bytes_until_nul(d, s, safe)) {
      return;
    }
  }
}
}  // namespace

extern "C" {
char* strncpy(char* __restrict dest, const char* __restrict src, std::size_t count) noexcept {
  if (count == 0) [[unlikely]] {
    return dest;
  }

  const std::size_t len = strnlen(src, count);
  memcpy(dest, src, len);
  if (len < count) {
    memset(dest + len, 0, count - len);
  }

  return dest;
}

char* strcpy(char* __restrict dest, const char* __restrict src) noexcept {
  const auto d = reinterpret_cast<std::uintptr_t>(dest);
  const auto s = reinterpret_cast<std::uintptr_t>(src);

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    strcpy_simd<simd::isa::kTuning.vec_width>(d, s);
  } else {
    strcpy_scalar(d, s);
  }

  return dest;
}
}  // extern "C"

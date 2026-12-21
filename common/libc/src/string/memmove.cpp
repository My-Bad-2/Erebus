#include <macros/compiler.h>

#include <cstring>

import std;
import erebus.base;
import erebus.simd;

namespace {
namespace simd = KLIB_NAMESPACE::simd;
[[gnu::always_inline]] void transfer_tiny(std::uintptr_t d, std::uintptr_t s,
                                          std::size_t count) noexcept {
  using simd::transfer;

  if (count >= 8) {
    transfer<std::uint64_t>(d, s, 0, count - 8);
  } else if (count >= 4) {
    transfer<std::uint32_t>(d, s, 0, count - 4);
  } else if (count >= 2) {
    transfer<std::uint16_t>(d, s, 0, count - 2);
  } else {
    transfer<std::uint8_t>(d, s, 0);
  }
}

template <std::size_t W>
[[gnu::always_inline]] void transfer_small_simd(std::uintptr_t d, std::uintptr_t s,
                                                std::size_t count) noexcept {
  using S = simd::Simd<W>;

  if (count <= 16) {
    transfer_tiny(d, s, count);
    return;
  }

  if (count <= W) {
    if constexpr (simd::isa::kCurrent.avx512) {
      S::copy_masked(d, s, 0, simd::low_bits(static_cast<std::uint32_t>(count)));
    } else if constexpr (W > 16) {
      simd::Simd<W / 2>::transfer(d, s, 0, count - (W / 2));
    }

    return;
  }

  if (count <= 2 * W) {
    S::transfer(d, s, 0, count - W);
    return;
  }

  S::transfer(d, s, 0, W, count - 2 * W, count - W);
}

[[gnu::always_inline]] void transfer_small_scalar(std::uintptr_t d, std::uintptr_t s,
                                                  std::size_t count) noexcept {
  using simd::transfer;

  if (count <= 16) {
    transfer_tiny(d, s, count);
  } else if (count <= 32) {
    transfer<std::uint64_t>(d, s, 0, 8, count - 16, count - 8);
  } else {
    transfer<std::uint64_t>(d, s, 0, 8, 16, 24, count - 32, count - 24, count - 16, count - 8);
  }
}

template <std::size_t W>
[[gnu::always_inline]] void memmove_overlap_simd(std::uintptr_t d, std::uintptr_t s,
                                                 std::size_t count) noexcept {
  using S = simd::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  std::size_t rem = count;
  if (d < s) {
    // Forward overlap: loading all 4*W bytes before storing guarantees [d, d+4*W) is disjoint
    // from future reads [s+4*W, s+count) for any (s - d) >= 1.
    for (; rem >= kStride; d += kStride, s += kStride, rem -= kStride) {
      S::transfer(d, s, 0, W, 2 * W, 3 * W);
    }

    if (rem > 0) {
      transfer_small_simd<W>(d, s, rem);
    }
  } else {
    // Backward overlap: storing [d+rem, d+rem+4*W) is disjoint from future reads [s, s+rem).
    while (rem >= kStride) {
      rem -= kStride;
      S::transfer(d + rem, s + rem, 0, W, 2 * W, 3 * W);
    }

    if (rem > 0) {
      transfer_small_simd<W>(d, s, rem);
    }
  }
}

[[maybe_unused, gnu::always_inline]] void memmove_overlap_scalar(std::uintptr_t d, std::uintptr_t s,
                                                                 std::size_t count) noexcept {
  using simd::transfer;

  std::size_t rem = count;
  if (d < s) {
    for (; rem >= 32; d += 32, s += 32, rem -= 32) {
      transfer<std::uint64_t>(d, s, 0, 8, 16, 24);
    }

    if (rem > 0) {
      transfer_small_scalar(d, s, rem);
    }
  } else {
    while (rem >= 32) {
      rem -= 32;
      transfer<std::uint64_t>(d + rem, s + rem, 24, 16, 8, 0);
    }

    if (rem > 0) {
      transfer_small_scalar(d, s, rem);
    }
  }
}
}  // namespace

extern "C" {
void* memmove(void* dest, const void* src, std::size_t count) noexcept {
  if (count == 0 || dest == src) [[unlikely]] {
    return dest;
  }

  auto d = reinterpret_cast<std::uintptr_t>(dest);
  auto s = reinterpret_cast<std::uintptr_t>(src);

  if (count <= 16) [[likely]] {
    transfer_tiny(d, s, count);
    return dest;
  }

  constexpr std::size_t kSmallLimit =
      simd::isa::kTuning.vec_width >= 16 ? (4 * simd::isa::kTuning.vec_width) : 64;
  if (count <= kSmallLimit) {
    if constexpr (simd::isa::kTuning.vec_width >= 16) {
      transfer_small_simd<simd::isa::kTuning.vec_width>(d, s, count);
    } else {
      transfer_small_scalar(d, s, count);
    }

    return dest;
  }

  // Disjoint buffers delegate directly to memcpy (aligned stores + non-temporal path).
  std::uintptr_t dist = d >= s ? (d - s) : (s - d);
  if (dist >= count) [[likely]] {
    return memcpy(dest, src, count);
  }

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    memmove_overlap_simd<simd::isa::kTuning.vec_width>(d, s, count);
  } else {
    memmove_overlap_scalar(d, s, count);
  }

  return dest;
}
}  // extern "C"

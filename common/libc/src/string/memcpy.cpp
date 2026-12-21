#include <macros/compiler.h>

#include <cstring>

import std;
import erebus.base;
import erebus.simd;

namespace {
namespace simd = KLIB_NAMESPACE::simd;
template <std::size_t W, bool NonTemporal>
[[gnu::always_inline]] void copy_large_simd(std::uintptr_t d, std::uintptr_t s,
                                            std::size_t count) noexcept {
  using S = simd::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  std::uintptr_t d_end = d + count;
  std::uintptr_t s_end = s + count;

  // Copy unaligned head, then advance `d` to a W-byte boundary.
  S::copy(d, s, 0);
  std::size_t step = W - (d & (W - 1));
  d += step;
  s += step;
  std::size_t rem = count - step;

  auto store_vec = [](void* dst, typename S::Vec v) noexcept {
    if constexpr (NonTemporal) {
      S::stream_store(dst, v);
    } else {
      S::store_aligned(dst, v);
    }
  };

  for (; rem >= kStride; d += kStride, s += kStride, rem -= kStride) {
    std::array v = {
        S::load(reinterpret_cast<const void*>(s + 0 * W)),
        S::load(reinterpret_cast<const void*>(s + 1 * W)),
        S::load(reinterpret_cast<const void*>(s + 2 * W)),
        S::load(reinterpret_cast<const void*>(s + 3 * W)),
    };

    store_vec(reinterpret_cast<void*>(d + 0 * W), v[0]);
    store_vec(reinterpret_cast<void*>(d + 1 * W), v[1]);
    store_vec(reinterpret_cast<void*>(d + 2 * W), v[2]);
    store_vec(reinterpret_cast<void*>(d + 3 * W), v[3]);
  }

  for (; rem >= W; d += W, s += W, rem -= W) {
    store_vec(reinterpret_cast<void*>(d), S::load(reinterpret_cast<const void*>(s)));
  }

  if constexpr (NonTemporal) {
    simd::sfence();
  }

  if (rem > 0) {
    S::copy(d_end - W, s_end - W, 0);
  }
}

template <std::size_t W>
[[gnu::always_inline]] void memcpy_simd(std::uintptr_t d, std::uintptr_t s,
                                        std::size_t count) noexcept {
  using S = simd::Simd<W>;

  if (count <= W) {
    if constexpr (simd::isa::kCurrent.avx512) {
      S::copy_masked(d, s, 0, simd::low_bits(static_cast<std::uint32_t>(count)));
    } else if constexpr (W > 16) {
      simd::Simd<W / 2>::copy(d, s, 0);
      simd::Simd<W / 2>::copy(d, s, count - (W / 2));
    }

    return;
  }

  if (count <= 2 * W) {
    S::copy(d, s, 0);
    S::copy(d, s, count - W);
    return;
  }

  if (count <= 4 * W) {
    S::copy(d, s, 0);
    S::copy(d, s, W);
    S::copy(d, s, count - 2 * W);
    S::copy(d, s, count - W);
    return;
  }

  if (count < simd::isa::kTuning.nt_threshold) [[likely]] {
    copy_large_simd<W, false>(d, s, count);
  } else {
    copy_large_simd<W, true>(d, s, count);
  }
}

[[maybe_unused, gnu::always_inline]] void memcpy_scalar(void* dest, const void* src,
                                                        std::uintptr_t d, std::uintptr_t s,
                                                        std::size_t count) noexcept {
  using simd::copy_chunk;

  if (count <= 32) {
    copy_chunk<std::uint64_t>(d, s, 0);
    copy_chunk<std::uint64_t>(d, s, 8);
    copy_chunk<std::uint64_t>(d, s, count - 16);
    copy_chunk<std::uint64_t>(d, s, count - 8);
    return;
  }

  if (count <= 64) {
    copy_chunk<std::uint64_t>(d, s, 0);
    copy_chunk<std::uint64_t>(d, s, 8);
    copy_chunk<std::uint64_t>(d, s, 16);
    copy_chunk<std::uint64_t>(d, s, 24);
    copy_chunk<std::uint64_t>(d, s, count - 32);
    copy_chunk<std::uint64_t>(d, s, count - 24);
    copy_chunk<std::uint64_t>(d, s, count - 16);
    copy_chunk<std::uint64_t>(d, s, count - 8);
    return;
  }

  if (count <= 256) {
    std::uintptr_t d_end = d + count;
    std::uintptr_t s_end = s + count;
    for (std::size_t rem = count; rem > 32; d += 32, s += 32, rem -= 32) {
      std::array v = {
          simd::load<std::uint64_t>(reinterpret_cast<const void*>(s + 0)),
          simd::load<std::uint64_t>(reinterpret_cast<const void*>(s + 8)),
          simd::load<std::uint64_t>(reinterpret_cast<const void*>(s + 16)),
          simd::load<std::uint64_t>(reinterpret_cast<const void*>(s + 24)),
      };

      simd::store(reinterpret_cast<void*>(d + 0), v[0]);
      simd::store(reinterpret_cast<void*>(d + 8), v[1]);
      simd::store(reinterpret_cast<void*>(d + 16), v[2]);
      simd::store(reinterpret_cast<void*>(d + 24), v[3]);
    }

    copy_chunk<std::uint64_t>(d_end - 32, s_end - 32, 0);
    copy_chunk<std::uint64_t>(d_end - 32, s_end - 32, 8);
    copy_chunk<std::uint64_t>(d_end - 32, s_end - 32, 16);
    copy_chunk<std::uint64_t>(d_end - 32, s_end - 32, 24);
    return;
  }

  simd::rep_movsb(dest, src, count);
}
}  // namespace

extern "C" {
void* memcpy(void* __restrict dest, const void* __restrict src, std::size_t count) noexcept {
  using simd::copy_chunk;

  auto d = reinterpret_cast<std::uintptr_t>(dest);
  auto s = reinterpret_cast<std::uintptr_t>(src);

  if (count <= 16) [[likely]] {
    if (count >= 8) {
      copy_chunk<std::uint64_t>(d, s, 0);
      copy_chunk<std::uint64_t>(d, s, count - 8);
    } else if (count >= 4) {
      copy_chunk<std::uint32_t>(d, s, 0);
      copy_chunk<std::uint32_t>(d, s, count - 4);
    } else if (count >= 2) {
      copy_chunk<std::uint16_t>(d, s, 0);
      copy_chunk<std::uint16_t>(d, s, count - 2);
    } else if (count == 1) {
      copy_chunk<std::uint8_t>(d, s, 0);
    }

    return dest;
  }

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    memcpy_simd<simd::isa::kTuning.vec_width>(d, s, count);
  } else {
    memcpy_scalar(dest, src, d, s, count);
  }

  return dest;
}
}  // extern "C"

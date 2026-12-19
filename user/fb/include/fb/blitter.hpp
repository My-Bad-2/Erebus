#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <simd/simd.hpp>
#include <utility>

namespace user::fb::blitter {
namespace detail {
[[gnu::always_inline]] inline void copy_scalar_wc(std::uint8_t*& dst, const std::uint8_t*& src,
                                                  std::size_t n) noexcept {
  for (; n >= 8; dst += 8, src += 8, n -= 8) {
    std::uint64_t v = 0;
    __builtin_memcpy(&v, src, 8);
    __builtin_memcpy(dst, &v, 8);
  }

  for (; n >= 4; dst += 4, src += 4, n -= 4) {
    std::uint32_t v = 0;
    __builtin_memcpy(&v, src, 4);
    __builtin_memcpy(dst, &v, 4);
  }

  while (n-- > 0) {
    *dst++ = *src++;
  }
}

[[gnu::always_inline]] inline void swap_rb_scalar_wc(std::uint8_t*& dst, const std::uint8_t*& src,
                                                     std::size_t bytes) noexcept {
  for (std::size_t i = 0; i < bytes; i += 4) {
    std::uint32_t px = 0;
    __builtin_memcpy(&px, src + i, 4);
    std::uint32_t out = ((px & 0x00FF0000) >> 16) | (px & 0xFF00FF00) | ((px & 0x000000FF) << 16);
    __builtin_memcpy(dst + i, &out, 4);
  }

  dst += bytes;
  src += bytes;
}

template <typename S>
[[nodiscard, gnu::always_inline]] S::Vec shuffle_swap_rb(typename S::Vec v) noexcept {
  if constexpr (S::kWidth == 16) {
#ifdef __SSSE3__
    const __m128i m = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    return _mm_shuffle_epi8(v, m);
#else
    const __m128i rb = _mm_and_si128(v, _mm_set1_epi32(0x00FF00FF));
    const __m128i ga = _mm_and_si128(v, _mm_set1_epi32(static_cast<int>(0xFF00FF00u)));
    return _mm_or_si128(ga, _mm_or_si128(_mm_slli_epi32(rb, 16), _mm_srli_epi32(rb, 16)));
#endif
  } else if constexpr (S::kWidth == 32) {
    const __m256i m = _mm256_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15, 2, 1,
                                       0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    return _mm256_shuffle_epi8(v, m);
  } else {
    static_assert(S::kWidth == 64);
    const __m512i m = _mm512_set4_epi32(0x0F0C0D0E, 0x0B08090A, 0x07040506, 0x03000102);
    return _mm512_shuffle_epi8(v, m);
  }
}
}  // namespace detail

// Streams `bytes` from WB `src` into WC `dst`. Caller issues a single ulib::simd::sfence() once all
// dirty rects are written.
[[gnu::always_inline]] inline void stream_copy(std::uint8_t* dest, const std::uint8_t* src,
                                               std::size_t bytes) noexcept {
  if (bytes == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;

  if (const std::uintptr_t mis = reinterpret_cast<std::uintptr_t>(dest) & (W - 1); mis != 0) {
    const std::size_t head = std::min(bytes, W - mis);
    detail::copy_scalar_wc(dest, src, head);
    bytes -= head;
  }

  for (; bytes >= STRIDE; dest += STRIDE, src += STRIDE, bytes -= STRIDE) {
    ulib::simd::prefetch_read<0>(src + STRIDE * 4);
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      const std::array<S::Vec, UNROLL> v = {S::load(src + I * W)...};
      (S::stream_store(dest + I * W, v[I]), ...);
    }(std::make_index_sequence<UNROLL>{});
  }

  for (; bytes >= W; dest += W, src += W, bytes -= W) {
    S::stream_store(dest, S::load(src));
  }

  if (bytes > 0) {
    detail::copy_scalar_wc(dest, src, bytes);
  }
}

// Streams `pixels` 32-bpp BGRX8888 pixels from WB `src` into WC `dst` as RGBX8888.
[[gnu::always_inline]] inline void stream_swap_rb(std::uint8_t* dst, const std::uint8_t* src,
                                                  std::size_t pixels) noexcept {
  if (pixels == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;
  std::size_t bytes = pixels * 4;

  // Non-4-byte-aligned destinations cannot be aligned to W in whole-pixel units.
  if ((reinterpret_cast<std::uintptr_t>(dst) & 3u) != 0) [[unlikely]] {
    detail::swap_rb_scalar_wc(dst, src, bytes);
    return;
  }

  const std::uintptr_t mis = reinterpret_cast<std::uintptr_t>(dst) & (W - 1);
  if (mis != 0) {
    const std::size_t head = std::min(bytes, W - mis);
    detail::swap_rb_scalar_wc(dst, src, head);
    bytes -= head;
  }

  for (; bytes >= STRIDE; dst += STRIDE, src += STRIDE, bytes -= STRIDE) {
    ulib::simd::prefetch_read<0>(src + STRIDE * 4);
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      (S::stream_store(dst + I * W, detail::shuffle_swap_rb<S>(S::load(src + I * W))), ...);
    }(std::make_index_sequence<UNROLL>{});
  }

  for (; bytes >= W; dst += W, src += W, bytes -= W) {
    S::stream_store(dst, detail::shuffle_swap_rb<S>(S::load(src)));
  }

  if (bytes > 0) {
    detail::swap_rb_scalar_wc(dst, src, bytes);
  }
}

// Fills `count` 32-bpp pixels in WB RAM using aligned SIMD vector stores.
[[gnu::always_inline]] inline void fill_u32(std::uint32_t* dst, std::size_t count,
                                            std::uint32_t color) noexcept {
  if (count == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;

  auto* out = reinterpret_cast<std::uint8_t*>(dst);
  std::size_t bytes = count * sizeof(std::uint32_t);

  if ((reinterpret_cast<std::uintptr_t>(out) & 3u) == 0) [[likely]] {
    while ((reinterpret_cast<std::uintptr_t>(out) & (W - 1)) != 0 && bytes >= 4) {
      __builtin_memcpy(out, &color, 4);
      out += 4;
      bytes -= 4;
    }

    if (bytes >= W) {
      const auto vec = S::broadcast_u32(color);
      for (; bytes >= STRIDE; out += STRIDE, bytes -= STRIDE) {
        [&]<std::size_t... I>(std::index_sequence<I...>) {
          (S::store_aligned(out + I * W, vec), ...);
        }(std::make_index_sequence<UNROLL>{});
      }

      for (; bytes >= W; out += W, bytes -= W) {
        S::store_aligned(out, vec);
      }
    }
  }

  for (; bytes >= 4; out += 4, bytes -= 4) {
    __builtin_memcpy(out, &color, 4);
  }
}
}  // namespace user::fb::blitter
module;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_chacha20;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::chacha20::avx2 {
namespace {
namespace simd = KLIB_NAMESPACE::simd;

[[gnu::always_inline, gnu::target("avx2")]] void qr(__m256i& a, __m256i& b, __m256i& c,
                                                    __m256i& d) noexcept {
  using V = simd::Vec256;
  a = V::add_u32(a, b);
  d = V::rotl_u32<16>(V::bit_xor(d, a));
  c = V::add_u32(c, d);
  b = V::rotl_u32<12>(V::bit_xor(b, c));
  a = V::add_u32(a, b);
  d = V::rotl_u32<8>(V::bit_xor(d, a));
  c = V::add_u32(c, d);
  b = V::rotl_u32<7>(V::bit_xor(b, c));
}

template <bool Xor>
[[gnu::always_inline, gnu::target("avx2")]] void emit_pair(std::byte* dst, std::size_t blk_lo,
                                                           std::size_t q, __m256i v) noexcept {
  constexpr std::size_t kBlk = crypto::chacha20::BLOCK_BYTES;
  __m128i lo = _mm256_castsi256_si128(v);
  __m128i hi = _mm256_extracti128_si256(v, 1);
  std::byte* p0 = dst + blk_lo * kBlk + q * 16;
  std::byte* p1 = dst + (blk_lo + 4) * kBlk + q * 16;
  if constexpr (Xor) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p0),
                     _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0)), lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p1),
                     _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1)), hi));
  } else {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p0), lo);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p1), hi);
  }
}
}  // namespace

template <bool Xor>
[[gnu::noinline, gnu::target("avx2")]] void stream_8blocks(crypto::chacha20::KeyView key,
                                                           std::uint32_t& counter,
                                                           crypto::chacha20::NonceView nonce,
                                                           std::span<std::byte>& data) noexcept {
  {
    using V = simd::Vec256;
    constexpr std::size_t kBlk = crypto::chacha20::BLOCK_BYTES;
    std::array<__m256i, 16> init{};
    WipeGuard guard{init};
    init[0] = V::broadcast_u32(SIGMA[0]);
    init[1] = V::broadcast_u32(SIGMA[1]);
    init[2] = V::broadcast_u32(SIGMA[2]);
    init[3] = V::broadcast_u32(SIGMA[3]);
    for (std::size_t i = 0; i < 8; ++i) {
      init[4 + i] = V::broadcast_u32(load_le32(key.subspan(4 * i).template first<4>()));
    }

    init[13] = V::broadcast_u32(load_le32(nonce.subspan(0).template first<4>()));
    init[14] = V::broadcast_u32(load_le32(nonce.subspan(4).template first<4>()));
    init[15] = V::broadcast_u32(load_le32(nonce.subspan(8).template first<4>()));

    while (data.size() >= 8 * kBlk) {
      init[12] = _mm256_setr_epi32(static_cast<int>(counter + 0u), static_cast<int>(counter + 1u),
                                   static_cast<int>(counter + 2u), static_cast<int>(counter + 3u),
                                   static_cast<int>(counter + 4u), static_cast<int>(counter + 5u),
                                   static_cast<int>(counter + 6u), static_cast<int>(counter + 7u));
      std::array<__m256i, 16> x = init;
      WipeGuard guard_x{x};
      for (int round = 0; round < 10; ++round) {
        qr(x[0], x[4], x[8], x[12]);
        qr(x[1], x[5], x[9], x[13]);
        qr(x[2], x[6], x[10], x[14]);
        qr(x[3], x[7], x[11], x[15]);

        qr(x[0], x[5], x[10], x[15]);
        qr(x[1], x[6], x[11], x[12]);
        qr(x[2], x[7], x[8], x[13]);
        qr(x[3], x[4], x[9], x[14]);
      }

      for (std::size_t i = 0; i < 16; ++i) {
        x[i] = V::add_u32(x[i], init[i]);
      }

      std::byte* dst = data.data();
      for (std::size_t q = 0; q < 4; ++q) {
        __m256i r0 = x[q * 4 + 0];
        __m256i r1 = x[q * 4 + 1];
        __m256i r2 = x[q * 4 + 2];
        __m256i r3 = x[q * 4 + 3];
        V::transpose4x4_u32(r0, r1, r2, r3);

        emit_pair<Xor>(dst, 0, q, r0);
        emit_pair<Xor>(dst, 1, q, r1);
        emit_pair<Xor>(dst, 2, q, r2);
        emit_pair<Xor>(dst, 3, q, r3);
      }

      counter += 8u;
      data = data.subspan(8 * kBlk);
    }
  }

  _mm256_zeroupper();
}

template void stream_8blocks<false>(crypto::chacha20::KeyView, std::uint32_t&,
                                    crypto::chacha20::NonceView, std::span<std::byte>&) noexcept;
template void stream_8blocks<true>(crypto::chacha20::KeyView, std::uint32_t&,
                                   crypto::chacha20::NonceView, std::span<std::byte>&) noexcept;
}  // namespace KLIB_NAMESPACE::crypto::detail::chacha20::avx2
#endif

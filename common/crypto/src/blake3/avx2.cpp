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
import :internal_blake3;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::blake3 {
namespace {
namespace simd = KLIB_NAMESPACE::simd;

[[gnu::always_inline, gnu::target("avx2")]] void g_avx2(std::array<__m256i, 16>& s, std::size_t a,
                                                        std::size_t b, std::size_t c, std::size_t d,
                                                        __m256i mx, __m256i my) noexcept {
  using V = simd::Vec256;
  s[a] = V::add_u32(V::add_u32(s[a], s[b]), mx);
  s[d] = V::rotr_u32<16>(V::bit_xor(s[d], s[a]));
  s[c] = V::add_u32(s[c], s[d]);
  s[b] = V::rotr_u32<12>(V::bit_xor(s[b], s[c]));
  s[a] = V::add_u32(V::add_u32(s[a], s[b]), my);
  s[d] = V::rotr_u32<8>(V::bit_xor(s[d], s[a]));
  s[c] = V::add_u32(s[c], s[d]);
  s[b] = V::rotr_u32<7>(V::bit_xor(s[b], s[c]));
}

template <std::size_t Round>
[[gnu::always_inline, gnu::target("avx2")]] void run_round_avx2(
    std::array<__m256i, 16>& s, const std::array<__m256i, 16>& m) noexcept {
  constexpr auto idx = MSG_SCHEDULE[Round];
  g_avx2(s, 0, 4, 8, 12, m[idx[0]], m[idx[1]]);
  g_avx2(s, 1, 5, 9, 13, m[idx[2]], m[idx[3]]);
  g_avx2(s, 2, 6, 10, 14, m[idx[4]], m[idx[5]]);
  g_avx2(s, 3, 7, 11, 15, m[idx[6]], m[idx[7]]);
  g_avx2(s, 0, 5, 10, 15, m[idx[8]], m[idx[9]]);
  g_avx2(s, 1, 6, 11, 12, m[idx[10]], m[idx[11]]);
  g_avx2(s, 2, 7, 8, 13, m[idx[12]], m[idx[13]]);
  g_avx2(s, 3, 4, 9, 14, m[idx[14]], m[idx[15]]);
}
}  // namespace

[[nodiscard, gnu::noinline, gnu::target("avx2")]] std::array<Cv, 8> hash_8_chunks_avx2(
    std::span<const std::byte, 8 * Blake3::CHUNK_BYTES> chunks, const Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept {
  std::array<Cv, 8> out{};
  {
    using V = simd::Vec256;
    constexpr std::size_t BLOCKS_PER_CHUNK = Blake3::CHUNK_BYTES / Blake3::BLOCK_BYTES;

    std::array<__m256i, 8> cv{};
    std::array<__m256i, 16> m{};
    std::array<__m256i, 16> v{};
    WipeGuard guard{cv, m, v};

    for (std::size_t i = 0; i < 8; ++i) {
      cv[i] = V::broadcast_u32(key_words[i]);
    }

    __m256i counter_lo =
        _mm256_setr_epi32(static_cast<int>(chunk_counter + 0), static_cast<int>(chunk_counter + 1),
                          static_cast<int>(chunk_counter + 2), static_cast<int>(chunk_counter + 3),
                          static_cast<int>(chunk_counter + 4), static_cast<int>(chunk_counter + 5),
                          static_cast<int>(chunk_counter + 6), static_cast<int>(chunk_counter + 7));
    __m256i counter_hi = _mm256_setr_epi32(
        static_cast<int>((chunk_counter + 0) >> 32), static_cast<int>((chunk_counter + 1) >> 32),
        static_cast<int>((chunk_counter + 2) >> 32), static_cast<int>((chunk_counter + 3) >> 32),
        static_cast<int>((chunk_counter + 4) >> 32), static_cast<int>((chunk_counter + 5) >> 32),
        static_cast<int>((chunk_counter + 6) >> 32), static_cast<int>((chunk_counter + 7) >> 32));
    __m256i iv0 = V::broadcast_u32(BLAKE3_IV[0]);
    __m256i iv1 = V::broadcast_u32(BLAKE3_IV[1]);
    __m256i iv2 = V::broadcast_u32(BLAKE3_IV[2]);
    __m256i iv3 = V::broadcast_u32(BLAKE3_IV[3]);
    __m256i block_len_v = V::broadcast_u32(Blake3::BLOCK_BYTES);

    for (std::size_t b = 0; b < BLOCKS_PER_CHUNK; ++b) {
      std::size_t off = b * Blake3::BLOCK_BYTES;
      for (std::size_t q = 0; q < 4; ++q) {
        std::size_t woff = off + q * 16;
        __m256i r0 = _mm256_set_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 4 * Blake3::CHUNK_BYTES + woff)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 0 * Blake3::CHUNK_BYTES + woff)));
        __m256i r1 = _mm256_set_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 5 * Blake3::CHUNK_BYTES + woff)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 1 * Blake3::CHUNK_BYTES + woff)));
        __m256i r2 = _mm256_set_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 6 * Blake3::CHUNK_BYTES + woff)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 2 * Blake3::CHUNK_BYTES + woff)));
        __m256i r3 = _mm256_set_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 7 * Blake3::CHUNK_BYTES + woff)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                          chunks.data() + 3 * Blake3::CHUNK_BYTES + woff)));
        V::transpose4x4_u32(r0, r1, r2, r3);
        m[q * 4 + 0] = r0;
        m[q * 4 + 1] = r1;
        m[q * 4 + 2] = r2;
        m[q * 4 + 3] = r3;
      }

      std::uint32_t block_flags = flags;
      if (b == 0) {
        block_flags |= FLAG_CHUNK_START;
      }

      if (b + 1 == BLOCKS_PER_CHUNK) {
        block_flags |= FLAG_CHUNK_END;
      }

      v[0] = cv[0];
      v[1] = cv[1];
      v[2] = cv[2];
      v[3] = cv[3];
      v[4] = cv[4];
      v[5] = cv[5];
      v[6] = cv[6];
      v[7] = cv[7];
      v[8] = iv0;
      v[9] = iv1;
      v[10] = iv2;
      v[11] = iv3;
      v[12] = counter_lo;
      v[13] = counter_hi;
      v[14] = block_len_v;
      v[15] = V::broadcast_u32(block_flags);

      run_round_avx2<0>(v, m);
      run_round_avx2<1>(v, m);
      run_round_avx2<2>(v, m);
      run_round_avx2<3>(v, m);
      run_round_avx2<4>(v, m);
      run_round_avx2<5>(v, m);
      run_round_avx2<6>(v, m);

      for (std::size_t i = 0; i < 8; ++i) {
        cv[i] = V::bit_xor(v[i], v[i + 8]);
      }
    }

    V::transpose4x4_u32(cv[0], cv[1], cv[2], cv[3]);
    V::transpose4x4_u32(cv[4], cv[5], cv[6], cv[7]);

    for (std::size_t k = 0; k < 4; ++k) {
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out[k].data()), _mm256_castsi256_si128(cv[k]));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out[k].data() + 4),
                       _mm256_castsi256_si128(cv[4 + k]));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out[k + 4].data()),
                       _mm256_extracti128_si256(cv[k], 1));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out[k + 4].data() + 4),
                       _mm256_extracti128_si256(cv[4 + k], 1));
    }
  }

  _mm256_zeroupper();
  return out;
}
}  // namespace KLIB_NAMESPACE::crypto::detail::blake3
#endif

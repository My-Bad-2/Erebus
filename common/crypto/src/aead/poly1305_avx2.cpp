module;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
#include <immintrin.h>
#endif
#include <macros/compiler.h>

module erebus.crypto;

import std;
import :bytes;
import :internal_poly1305;

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
namespace KLIB_NAMESPACE::crypto::detail::poly1305 {
namespace {
[[nodiscard, gnu::always_inline, gnu::target("avx2")]] std::uint64_t hsum_u64(__m256i v) noexcept {
  __m128i sum128 = _mm_add_epi64(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
  __m128i hi = _mm_unpackhi_epi64(sum128, sum128);
  return static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_add_epi64(sum128, hi)));
}
}  // namespace

[[gnu::noinline, gnu::target("avx2")]] void fold_4blocks_avx2(
    const std::array<std::array<std::uint32_t, 5>, 4>& rpow, std::uint64_t& h0, std::uint64_t& h1,
    std::uint64_t& h2, std::span<const std::byte>& data) noexcept {
  // Lane 0 multiplies block 0 by r^4, lane 1 by r^3, lane 2 by r^2, lane 3 by r^1.
  __m256i r0 = _mm256_setr_epi64x(rpow[3][0], rpow[2][0], rpow[1][0], rpow[0][0]);
  __m256i r1 = _mm256_setr_epi64x(rpow[3][1], rpow[2][1], rpow[1][1], rpow[0][1]);
  __m256i r2 = _mm256_setr_epi64x(rpow[3][2], rpow[2][2], rpow[1][2], rpow[0][2]);
  __m256i r3 = _mm256_setr_epi64x(rpow[3][3], rpow[2][3], rpow[1][3], rpow[0][3]);
  __m256i r4 = _mm256_setr_epi64x(rpow[3][4], rpow[2][4], rpow[1][4], rpow[0][4]);

  __m256i five = _mm256_set1_epi64x(5);
  __m256i s1 = _mm256_mul_epu32(r1, five);
  __m256i s2 = _mm256_mul_epu32(r2, five);
  __m256i s3 = _mm256_mul_epu32(r3, five);
  __m256i s4 = _mm256_mul_epu32(r4, five);

  __m256i mask26 = _mm256_set1_epi64x(static_cast<long long>(MASK26));
  __m256i hibit = _mm256_set1_epi64x(1l << 24);

  while (data.size() >= 64) {
    carry_donna(h0, h1, h2);
    carry_donna(h0, h1, h2);
    auto hl = to_limbs26(h0, h1, h2);

    std::uint64_t a0 = load_le64(data.subspan(0).first<8>());
    std::uint64_t a1 = load_le64(data.subspan(8).first<8>());
    std::uint64_t b0 = load_le64(data.subspan(16).first<8>());
    std::uint64_t b1 = load_le64(data.subspan(24).first<8>());
    std::uint64_t c0 = load_le64(data.subspan(32).first<8>());
    std::uint64_t c1 = load_le64(data.subspan(40).first<8>());
    std::uint64_t d0 = load_le64(data.subspan(48).first<8>());
    std::uint64_t d1 = load_le64(data.subspan(56).first<8>());

    __m256i lo = _mm256_setr_epi64x(static_cast<long long>(a0), static_cast<long long>(b0),
                                    static_cast<long long>(c0), static_cast<long long>(d0));
    __m256i hi = _mm256_setr_epi64x(static_cast<long long>(a1), static_cast<long long>(b1),
                                    static_cast<long long>(c1), static_cast<long long>(d1));

    __m256i m0 = _mm256_and_si256(lo, mask26);
    __m256i m1 = _mm256_and_si256(_mm256_srli_epi64(lo, 26), mask26);
    __m256i m2 = _mm256_and_si256(
        _mm256_or_si256(_mm256_srli_epi64(lo, 52), _mm256_slli_epi64(hi, 12)), mask26);
    __m256i m3 = _mm256_and_si256(_mm256_srli_epi64(hi, 14), mask26);
    __m256i m4 = _mm256_or_si256(_mm256_srli_epi64(hi, 40), hibit);

    m0 = _mm256_add_epi64(m0, _mm256_setr_epi64x(hl[0], 0, 0, 0));
    m1 = _mm256_add_epi64(m1, _mm256_setr_epi64x(hl[1], 0, 0, 0));
    m2 = _mm256_add_epi64(m2, _mm256_setr_epi64x(hl[2], 0, 0, 0));
    m3 = _mm256_add_epi64(m3, _mm256_setr_epi64x(hl[3], 0, 0, 0));
    m4 = _mm256_add_epi64(m4, _mm256_setr_epi64x(hl[4], 0, 0, 0));

    __m256i acc0 = _mm256_mul_epu32(m0, r0);
    acc0 = _mm256_add_epi64(acc0, _mm256_mul_epu32(m1, s4));
    acc0 = _mm256_add_epi64(acc0, _mm256_mul_epu32(m2, s3));
    acc0 = _mm256_add_epi64(acc0, _mm256_mul_epu32(m3, s2));
    acc0 = _mm256_add_epi64(acc0, _mm256_mul_epu32(m4, s1));

    __m256i acc1 = _mm256_mul_epu32(m0, r1);
    acc1 = _mm256_add_epi64(acc1, _mm256_mul_epu32(m1, r0));
    acc1 = _mm256_add_epi64(acc1, _mm256_mul_epu32(m2, s4));
    acc1 = _mm256_add_epi64(acc1, _mm256_mul_epu32(m3, s3));
    acc1 = _mm256_add_epi64(acc1, _mm256_mul_epu32(m4, s2));

    __m256i acc2 = _mm256_mul_epu32(m0, r2);
    acc2 = _mm256_add_epi64(acc2, _mm256_mul_epu32(m1, r1));
    acc2 = _mm256_add_epi64(acc2, _mm256_mul_epu32(m2, r0));
    acc2 = _mm256_add_epi64(acc2, _mm256_mul_epu32(m3, s4));
    acc2 = _mm256_add_epi64(acc2, _mm256_mul_epu32(m4, s3));

    __m256i acc3 = _mm256_mul_epu32(m0, r3);
    acc3 = _mm256_add_epi64(acc3, _mm256_mul_epu32(m1, r2));
    acc3 = _mm256_add_epi64(acc3, _mm256_mul_epu32(m2, r1));
    acc3 = _mm256_add_epi64(acc3, _mm256_mul_epu32(m3, r0));
    acc3 = _mm256_add_epi64(acc3, _mm256_mul_epu32(m4, s4));

    __m256i acc4 = _mm256_mul_epu32(m0, r4);
    acc4 = _mm256_add_epi64(acc4, _mm256_mul_epu32(m1, r3));
    acc4 = _mm256_add_epi64(acc4, _mm256_mul_epu32(m2, r2));
    acc4 = _mm256_add_epi64(acc4, _mm256_mul_epu32(m3, r1));
    acc4 = _mm256_add_epi64(acc4, _mm256_mul_epu32(m4, r0));

    std::uint64_t t0 = hsum_u64(acc0);
    std::uint64_t t1 = hsum_u64(acc1);
    std::uint64_t t2 = hsum_u64(acc2);
    std::uint64_t t3 = hsum_u64(acc3);
    std::uint64_t t4 = hsum_u64(acc4);

    // Carry-propagate radix-2^26 limbs and fold back into Donna-64.
    std::uint64_t c = t0 >> 26;
    t0 &= MASK26;
    t1 += c;
    c = t1 >> 26;
    t1 &= MASK26;
    t2 += c;
    c = t2 >> 26;
    t2 &= MASK26;
    t3 += c;
    c = t3 >> 26;
    t3 &= MASK26;
    t4 += c;
    c = t4 >> 26;
    t4 &= MASK26;
    t0 += c * 5;
    c = t0 >> 26;
    t0 &= MASK26;
    t1 += c;
    c = t1 >> 26;
    t1 &= MASK26;
    t2 += c;

    h0 = t0 + ((t1 & 0x3FFFFul) << 26);
    h1 = (t1 >> 18) + (t2 << 8) + ((t3 & 0x3FFul) << 34);
    h2 = (t3 >> 10) + (t4 << 16);
    carry_donna(h0, h1, h2);

    data = data.subspan(64);
  }

  _mm256_zeroupper();
}
}  // namespace KLIB_NAMESPACE::crypto::detail::poly1305
#endif

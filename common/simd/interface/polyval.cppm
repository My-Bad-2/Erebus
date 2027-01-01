module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

export module erebus.simd:polyval;

import std;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-WTU-local-entity-exposure"

export namespace KLIB_NAMESPACE::simd {
#ifdef __SSE2__
// Callers must runtime-gate via CPUID/XCR0 and wrap calls in matching [[gnu::target("...")]] fns.
// GF(2^128) mod P(x) = x^128 + x^127 + x^126 + x^121 + 1, computing a * b * x^-128.
template <int Imm>
[[nodiscard, gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline __m128i clmul(
    __m128i a, __m128i b) noexcept {
  return _mm_clmulepi64_si128(a, b, Imm);
}

[[gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline void polyval_mul_unreduced(
    __m128i a, __m128i b, __m128i& lo, __m128i& hi) noexcept {
  __m128i c0 = _mm_clmulepi64_si128(a, b, 0x00);
  __m128i c1a = _mm_clmulepi64_si128(a, b, 0x01);
  __m128i c1b = _mm_clmulepi64_si128(a, b, 0x10);
  __m128i c2 = _mm_clmulepi64_si128(a, b, 0x11);
  __m128i mid = _mm_xor_si128(c1a, c1b);
  lo = _mm_xor_si128(c0, _mm_slli_si128(mid, 8));
  hi = _mm_xor_si128(c2, _mm_srli_si128(mid, 8));
}

// Montgomery reduction by P(x) = x^128 + Q*x^64 + 1 (Q = 0xC200'0000'0000'0000).
// Two steps cancel low halves via c == c*Q*x^64 + c*x^128 (mod P(x)), leaving C * x^-128.
[[nodiscard, gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline __m128i polyval_reduce(
    __m128i lo, __m128i hi) noexcept {
  __m128i q = _mm_set_epi64x(0, static_cast<long long>(0xC200'0000'0000'0000ul));
  __m128i t1 = _mm_clmulepi64_si128(lo, q, 0x00);
  __m128i d1 = _mm_xor_si128(_mm_srli_si128(lo, 8), t1);
  __m128i d2 = _mm_xor_si128(hi, _mm_xor_si128(lo, _mm_srli_si128(t1, 8)));

  __m128i t2 = _mm_clmulepi64_si128(d1, q, 0x00);
  __m128i res_lo = _mm_xor_si128(d2, t2);
  __m128i res_hi = _mm_xor_si128(_mm_srli_si128(hi, 8), _mm_xor_si128(d1, _mm_srli_si128(t2, 8)));
  return _mm_unpacklo_epi64(res_lo, res_hi);
}

[[nodiscard, gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline __m128i polyval_mul(
    __m128i a, __m128i b) noexcept {
  __m128i lo{};
  __m128i hi{};
  polyval_mul_unreduced(a, b, lo, hi);
  return polyval_reduce(lo, hi);
}

[[gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline void polyval_accum_unreduced(
    __m128i a, __m128i b, __m128i& acc_lo, __m128i& acc_hi, __m128i& acc_mid) noexcept {
  acc_lo = _mm_xor_si128(acc_lo, _mm_clmulepi64_si128(a, b, 0x00));
  acc_hi = _mm_xor_si128(acc_hi, _mm_clmulepi64_si128(a, b, 0x11));
  acc_mid = _mm_xor_si128(acc_mid, _mm_clmulepi64_si128(a, b, 0x01));
  acc_mid = _mm_xor_si128(acc_mid, _mm_clmulepi64_si128(a, b, 0x10));
}

[[nodiscard, gnu::always_inline, gnu::target("pclmul,sse4.1")]] inline __m128i polyval_finish_accum(
    __m128i acc_lo, __m128i acc_hi, __m128i acc_mid) noexcept {
  __m128i lo = _mm_xor_si128(acc_lo, _mm_slli_si128(acc_mid, 8));
  __m128i hi = _mm_xor_si128(acc_hi, _mm_srli_si128(acc_mid, 8));
  return polyval_reduce(lo, hi);
}

template <int Imm>
[[nodiscard, gnu::always_inline, gnu::target("avx2,vpclmulqdq")]] inline __m256i clmul(
    __m256i a, __m256i b) noexcept {
  return _mm256_clmulepi64_epi128(a, b, Imm);
}

[[gnu::always_inline, gnu::target("avx2,vpclmulqdq")]] inline void polyval_accum_unreduced(
    __m256i a, __m256i b, __m256i& acc_lo, __m256i& acc_hi, __m256i& acc_mid) noexcept {
  acc_lo = _mm256_xor_si256(acc_lo, _mm256_clmulepi64_epi128(a, b, 0x00));
  acc_hi = _mm256_xor_si256(acc_hi, _mm256_clmulepi64_epi128(a, b, 0x11));
  acc_mid = _mm256_xor_si256(acc_mid, _mm256_clmulepi64_epi128(a, b, 0x01));
  acc_mid = _mm256_xor_si256(acc_mid, _mm256_clmulepi64_epi128(a, b, 0x10));
}

[[nodiscard, gnu::always_inline, gnu::target("avx2,vpclmulqdq")]] inline __m256i polyval_reduce(
    __m256i lo, __m256i hi) noexcept {
  __m256i q = _mm256_set_epi64x(0, static_cast<long long>(0xC200'0000'0000'0000ul), 0,
                                static_cast<long long>(0xC200'0000'0000'0000ul));
  __m256i t1 = _mm256_clmulepi64_epi128(lo, q, 0x00);
  __m256i d1 = _mm256_xor_si256(_mm256_srli_si256(lo, 8), t1);
  __m256i d2 = _mm256_xor_si256(hi, _mm256_xor_si256(lo, _mm256_srli_si256(t1, 8)));

  __m256i t2 = _mm256_clmulepi64_epi128(d1, q, 0x00);
  __m256i res_lo = _mm256_xor_si256(d2, t2);
  __m256i res_hi =
      _mm256_xor_si256(_mm256_srli_si256(hi, 8), _mm256_xor_si256(d1, _mm256_srli_si256(t2, 8)));
  return _mm256_unpacklo_epi64(res_lo, res_hi);
}

[[nodiscard, gnu::always_inline, gnu::target("avx2,vpclmulqdq")]] inline __m256i
polyval_finish_accum(__m256i acc_lo, __m256i acc_hi, __m256i acc_mid) noexcept {
  __m256i lo = _mm256_xor_si256(acc_lo, _mm256_slli_si256(acc_mid, 8));
  __m256i hi = _mm256_xor_si256(acc_hi, _mm256_srli_si256(acc_mid, 8));
  return polyval_reduce(lo, hi);
}
#endif
}  // namespace KLIB_NAMESPACE::simd

#pragma clang diagnostic pop

module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

export module erebus.simd:aes;

import std;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-WTU-local-entity-exposure"

export namespace KLIB_NAMESPACE::simd {
#ifdef __SSE2__
// Callers must runtime-gate via CPUID/XCR0 and wrap calls in matching [[gnu::target("...")]] fns.
[[nodiscard, gnu::always_inline, gnu::target("aes,sse4.1")]] inline __m128i aes_enc(
    __m128i state, __m128i rkey) noexcept {
  return _mm_aesenc_si128(state, rkey);
}

[[nodiscard, gnu::always_inline, gnu::target("aes,sse4.1")]] inline __m128i aes_enclast(
    __m128i state, __m128i rkey) noexcept {
  return _mm_aesenclast_si128(state, rkey);
}

template <int Rcon>
[[nodiscard, gnu::always_inline, gnu::target("aes,sse4.1")]] inline __m128i aes128_expand_step(
    __m128i key) noexcept {
  __m128i t = _mm_aeskeygenassist_si128(key, Rcon);
  t = _mm_shuffle_epi32(t, 0xFF);
  key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
  key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
  key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
  return _mm_xor_si128(key, t);
}

template <int Rcon>
[[nodiscard, gnu::always_inline, gnu::target("aes,sse4.1")]] inline __m128i aes256_expand_step1(
    __m128i lo, __m128i hi) noexcept {
  __m128i t = _mm_aeskeygenassist_si128(hi, Rcon);
  t = _mm_shuffle_epi32(t, 0xFF);
  lo = _mm_xor_si128(lo, _mm_slli_si128(lo, 4));
  lo = _mm_xor_si128(lo, _mm_slli_si128(lo, 4));
  lo = _mm_xor_si128(lo, _mm_slli_si128(lo, 4));
  return _mm_xor_si128(lo, t);
}

[[nodiscard, gnu::always_inline, gnu::target("aes,sse4.1")]] inline __m128i aes256_expand_step2(
    __m128i lo, __m128i hi) noexcept {
  __m128i t = _mm_aeskeygenassist_si128(lo, 0x00);
  t = _mm_shuffle_epi32(t, 0xAA);
  hi = _mm_xor_si128(hi, _mm_slli_si128(hi, 4));
  hi = _mm_xor_si128(hi, _mm_slli_si128(hi, 4));
  hi = _mm_xor_si128(hi, _mm_slli_si128(hi, 4));
  return _mm_xor_si128(hi, t);
}

[[nodiscard, gnu::always_inline, gnu::target("avx2,vaes")]] inline __m256i aes_enc(
    __m256i state, __m256i rkey) noexcept {
  return _mm256_aesenc_epi128(state, rkey);
}

[[nodiscard, gnu::always_inline, gnu::target("avx2,vaes")]] inline __m256i aes_enclast(
    __m256i state, __m256i rkey) noexcept {
  return _mm256_aesenclast_epi128(state, rkey);
}
#endif
}  // namespace KLIB_NAMESPACE::simd

#pragma clang diagnostic pop

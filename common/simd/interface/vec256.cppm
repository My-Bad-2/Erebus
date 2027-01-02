module;

#ifdef __SSE2__
#include <immintrin.h>
#endif
#include <macros/compiler.h>

export module erebus.simd:vec256;

import std;
import :vec128;
import erebus.base;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-WTU-local-entity-exposure"

export namespace KLIB_NAMESPACE::simd::detail {
#ifdef __AVX2__
template <>
struct Ops<32> {
  using Vec = __m256i;
  using Mask = std::uint32_t;

  [[nodiscard, gnu::always_inline]] static Vec load(const void* p) noexcept {
    return _mm256_loadu_si256(static_cast<const Vec*>(p));
  }

  [[gnu::always_inline]] static void store(void* p, Vec v) noexcept {
    _mm256_storeu_si256(static_cast<Vec*>(p), v);
  }

  [[nodiscard, gnu::always_inline]] static Vec load_aligned(const void* p) noexcept {
    auto addr = maths::align_down(reinterpret_cast<std::uintptr_t>(p), 32u);
    return _mm256_load_si256(std::assume_aligned<32>(reinterpret_cast<const Vec*>(addr)));
  }

  [[gnu::always_inline]] static void store_aligned(void* p, Vec v) noexcept {
    _mm256_store_si256(std::assume_aligned<32>(static_cast<Vec*>(p)), v);
  }

  [[gnu::always_inline]] static void stream_store(void* p, Vec v) noexcept {
    _mm256_stream_si256(std::assume_aligned<32>(static_cast<Vec*>(p)), v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec zero() noexcept {
    return _mm256_setzero_si256();
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast(std::uint8_t b) noexcept {
    return _mm256_set1_epi8(static_cast<char>(b));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast_u32(std::uint32_t v) noexcept {
    return _mm256_set1_epi32(static_cast<int>(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask movemask(Vec v) noexcept {
    return static_cast<Mask>(_mm256_movemask_epi8(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask eq_mask(Vec a, Vec b) noexcept {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
    return static_cast<Mask>(_mm256_cmpeq_epi8_mask(a, b));
#else
    return movemask(_mm256_cmpeq_epi8(a, b));
#endif
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask neq_mask(Vec a, Vec b) noexcept {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
    return static_cast<Mask>(_mm256_cmpneq_epi8_mask(a, b));
#else
    return ~eq_mask(a, b);
#endif
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static bool is_all_zero(Vec v) noexcept {
    return _mm256_testz_si256(v, v) != 0;
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec expand_bits_u32(std::uint16_t mask,
                                                                           Vec on,
                                                                           Vec off) noexcept {
#if defined(__AVX512F__) && defined(__AVX512VL__)
    return _mm256_mask_blend_epi32(static_cast<__mmask8>(mask), off, on);
#else
    Vec v = _mm256_set1_epi32(static_cast<int>(mask));
    Vec bits = _mm256_setr_epi32(1 << 0, 1 << 1, 1 << 2, 1 << 3, 1 << 4, 1 << 5, 1 << 6, 1 << 7);
    Vec eq = _mm256_cmpeq_epi32(_mm256_and_si256(v, bits), bits);
    return _mm256_blendv_epi8(off, on, eq);
#endif
  }

#if defined(__AVX512BW__) && defined(__AVX512VL__)
  [[nodiscard, gnu::always_inline]] static Vec load_masked(const void* p, __mmask32 m) noexcept {
    return _mm256_maskz_loadu_epi8(m, p);
  }

  [[gnu::always_inline]] static void store_masked(void* p, Vec v, __mmask32 m) noexcept {
    _mm256_mask_storeu_epi8(p, m, v);
  }
#endif
};
#endif
}  // namespace KLIB_NAMESPACE::simd::detail

export namespace KLIB_NAMESPACE::simd {
#ifdef __SSE2__
// Callers must runtime-gate on AVX2 via CPUID/XCR0 and wrap calls in [[gnu::target("avx2")]].
struct Vec256 {
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i load(
      const void* p) noexcept {
    return _mm256_loadu_si256(static_cast<const __m256i*>(p));
  }

  [[gnu::always_inline, gnu::target("avx2")]] static inline void store(void* p,
                                                                       __m256i v) noexcept {
    _mm256_storeu_si256(static_cast<__m256i*>(p), v);
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i load_aligned(
      const void* p) noexcept {
    return _mm256_load_si256(std::assume_aligned<32>(static_cast<const __m256i*>(p)));
  }

  [[gnu::always_inline, gnu::target("avx2")]] static inline void store_aligned(void* p,
                                                                               __m256i v) noexcept {
    _mm256_store_si256(std::assume_aligned<32>(static_cast<__m256i*>(p)), v);
  }

  [[gnu::always_inline, gnu::target("avx2")]] static void xor_store(void* p, __m256i v) noexcept {
    _mm256_storeu_si256(static_cast<__m256i*>(p),
                        _mm256_xor_si256(_mm256_loadu_si256(static_cast<const __m256i*>(p)), v));
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i zero() noexcept {
    return _mm256_setzero_si256();
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i broadcast_u32(
      std::uint32_t v) noexcept {
    return _mm256_set1_epi32(static_cast<int>(v));
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i broadcast_u64(
      std::uint64_t v) noexcept {
    return _mm256_set1_epi64x(static_cast<long long>(v));
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i add_u32(
      __m256i a, __m256i b) noexcept {
    return _mm256_add_epi32(a, b);
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i add_u64(
      __m256i a, __m256i b) noexcept {
    return _mm256_add_epi64(a, b);
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i mul_epu32(
      __m256i a, __m256i b) noexcept {
    return _mm256_mul_epu32(a, b);
  }

  template <int N>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i shl_u64(
      __m256i v) noexcept {
    return _mm256_slli_epi64(v, N);
  }

  template <int N>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i shr_u64(
      __m256i v) noexcept {
    return _mm256_srli_epi64(v, N);
  }

  template <int I0, int I1, int I2, int I3>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i shuffle_u32(
      __m256i v) noexcept {
    static_assert(I0 >= 0 && I0 < 4 && I1 >= 0 && I1 < 4 && I2 >= 0 && I2 < 4 && I3 >= 0 && I3 < 4,
                  "Shuffle lane indices must be in [0, 3]");
    return _mm256_shuffle_epi32(v, _MM_SHUFFLE(I3, I2, I1, I0));
  }

  [[gnu::always_inline, gnu::target("avx2")]] static inline void zeroupper() noexcept {
    _mm256_zeroupper();
  }

  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static inline __m256i bit_xor(
      __m256i a, __m256i b) noexcept {
    return _mm256_xor_si256(a, b);
  }

  template <int N>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i rotl_u32(
      __m256i v) noexcept {
    static_assert(N > 0 && N < 32, "Rotation count must be in [1, 31]");
    if constexpr (N == 16) {
      __m256i shuf = _mm256_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13, 2, 3, 0,
                                      1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13);
      return _mm256_shuffle_epi8(v, shuf);
    } else if constexpr (N == 8) {
      __m256i shuf = _mm256_setr_epi8(3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14, 3, 0, 1,
                                      2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14);
      return _mm256_shuffle_epi8(v, shuf);
    } else if constexpr (N == 24) {
      __m256i shuf = _mm256_setr_epi8(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12, 1, 2, 3,
                                      0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
      return _mm256_shuffle_epi8(v, shuf);
    } else {
      return _mm256_or_si256(_mm256_slli_epi32(v, N), _mm256_srli_epi32(v, 32 - N));
    }
  }

  template <int N>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i rotr_u32(
      __m256i v) noexcept {
    static_assert(N > 0 && N < 32, "Rotation count must be in [1, 31]");
    return rotl_u32<32 - N>(v);
  }

  template <int N>
  [[nodiscard, gnu::always_inline, gnu::target("avx2")]] static __m256i rotr_u64(
      __m256i v) noexcept {
    static_assert(N > 0 && N < 64, "Rotation count must be in [1, 63]");
    if constexpr (N == 16) {
      __m256i shuf = _mm256_setr_epi8(2, 3, 4, 5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9, 2, 3, 4,
                                      5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9);
      return _mm256_shuffle_epi8(v, shuf);
    } else if constexpr (N == 24) {
      __m256i shuf = _mm256_setr_epi8(3, 4, 5, 6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10, 3, 4, 5,
                                      6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10);
      return _mm256_shuffle_epi8(v, shuf);
    } else if constexpr (N == 32) {
      return _mm256_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1));
    } else {
      return _mm256_or_si256(_mm256_srli_epi64(v, N), _mm256_slli_epi64(v, 64 - N));
    }
  }

  [[gnu::always_inline, gnu::target("avx2")]] static void transpose4x4_u32(__m256i& r0, __m256i& r1,
                                                                           __m256i& r2,
                                                                           __m256i& r3) noexcept {
    __m256i t0 = _mm256_unpacklo_epi32(r0, r1);
    __m256i t1 = _mm256_unpackhi_epi32(r0, r1);
    __m256i t2 = _mm256_unpacklo_epi32(r2, r3);
    __m256i t3 = _mm256_unpackhi_epi32(r2, r3);
    r0 = _mm256_unpacklo_epi64(t0, t2);
    r1 = _mm256_unpackhi_epi64(t0, t2);
    r2 = _mm256_unpacklo_epi64(t1, t3);
    r3 = _mm256_unpackhi_epi64(t1, t3);
  }
};
#endif
}  // namespace KLIB_NAMESPACE::simd

#pragma clang diagnostic pop

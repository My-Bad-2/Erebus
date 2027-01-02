module;

#include <immintrin.h>
#include <macros/compiler.h>

export module erebus.simd:vec128;

import std;
import erebus.base;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-WTU-local-entity-exposure"

export namespace KLIB_NAMESPACE::simd::detail {
template <std::size_t N>
struct Ops;

#ifdef __SSE2__
template <>
struct Ops<16> {
  using Vec = __m128i;
  using Mask = std::uint32_t;

  [[nodiscard, gnu::always_inline]] static inline Vec load(const void* p) noexcept {
    return _mm_loadu_si128(static_cast<const Vec*>(p));
  }

  [[gnu::always_inline]] static inline void store(void* p, Vec v) noexcept {
    _mm_storeu_si128(static_cast<Vec*>(p), v);
  }

  [[nodiscard, gnu::always_inline]] static Vec load_aligned(const void* p) noexcept {
    auto addr = maths::align_down(reinterpret_cast<std::uintptr_t>(p), 16u);
    return _mm_load_si128(std::assume_aligned<16>(reinterpret_cast<const Vec*>(addr)));
  }

  [[gnu::always_inline]] static void store_aligned(void* p, Vec v) noexcept {
    _mm_store_si128(std::assume_aligned<16>(static_cast<Vec*>(p)), v);
  }

  [[gnu::always_inline]] static void stream_store(void* p, Vec v) noexcept {
    _mm_stream_si128(std::assume_aligned<16>(static_cast<Vec*>(p)), v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec zero() noexcept {
    return _mm_setzero_si128();
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast(std::uint8_t b) noexcept {
    return _mm_set1_epi8(static_cast<char>(b));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec broadcast_u32(
      std::uint32_t v) noexcept {
    return _mm_set1_epi32(static_cast<int>(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec make_u32(std::uint32_t a,
                                                                    std::uint32_t b,
                                                                    std::uint32_t c,
                                                                    std::uint32_t d) noexcept {
    return _mm_setr_epi32(static_cast<int>(a), static_cast<int>(b), static_cast<int>(c),
                          static_cast<int>(d));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec add_u32(Vec a, Vec b) noexcept {
    return _mm_add_epi32(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec add_u64(Vec a, Vec b) noexcept {
    return _mm_add_epi64(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec mul_epu32(Vec a, Vec b) noexcept {
    return _mm_mul_epu32(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec broadcast_u64(
      std::uint64_t v) noexcept {
    return _mm_set1_epi64x(static_cast<long long>(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec make_u64(
      std::uint64_t lo, std::uint64_t hi) noexcept {
    return _mm_set_epi64x(static_cast<long long>(hi), static_cast<long long>(lo));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_and(Vec a, Vec b) noexcept {
    return _mm_and_si128(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_or(Vec a, Vec b) noexcept {
    return _mm_or_si128(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_andnot(Vec a, Vec b) noexcept {
    return _mm_andnot_si128(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static inline Vec bit_xor(Vec a, Vec b) noexcept {
    return _mm_xor_si128(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec unpacklo_u64(Vec a, Vec b) noexcept {
    return _mm_unpacklo_epi64(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec unpackhi_u64(Vec a, Vec b) noexcept {
    return _mm_unpackhi_epi64(a, b);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shl_u32(Vec v) noexcept {
    return _mm_slli_epi32(v, N);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shr_u32(Vec v) noexcept {
    return _mm_srli_epi32(v, N);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shl_u64(Vec v) noexcept {
    return _mm_slli_epi64(v, N);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shr_u64(Vec v) noexcept {
    return _mm_srli_epi64(v, N);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec rotr_u64(Vec v) noexcept {
    static_assert(N > 0 && N < 64, "Rotation count must be in [1, 63]");
#if defined(__AVX512F__) && defined(__AVX512VL__)
    return _mm_ror_epi64(v, N);
#elif defined(__SSSE3__)
    if constexpr (N == 16) {
      Vec shuf = _mm_setr_epi8(2, 3, 4, 5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9);
      return _mm_shuffle_epi8(v, shuf);
    } else if constexpr (N == 24) {
      Vec shuf = _mm_setr_epi8(3, 4, 5, 6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10);
      return _mm_shuffle_epi8(v, shuf);
    } else if constexpr (N == 32) {
      return _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1));
    } else {
      return _mm_or_si128(_mm_srli_epi64(v, N), _mm_slli_epi64(v, 64 - N));
    }
#else
    if constexpr (N == 32) {
      return _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1));
    } else {
      return _mm_or_si128(_mm_srli_epi64(v, N), _mm_slli_epi64(v, 64 - N));
    }
#endif
  }

#ifdef __SSSE3__
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shuffle_bytes(Vec v, Vec idx) noexcept {
    return _mm_shuffle_epi8(v, idx);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bswap_u32(Vec v) noexcept {
    Vec shuf = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    return _mm_shuffle_epi8(v, shuf);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bswap_u64(Vec v) noexcept {
    Vec shuf = _mm_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8);
    return _mm_shuffle_epi8(v, shuf);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bswap_128(Vec v) noexcept {
    Vec shuf = _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
    return _mm_shuffle_epi8(v, shuf);
  }
#endif

  [[gnu::always_inline]] static void transpose4x4_u32(Vec& r0, Vec& r1, Vec& r2, Vec& r3) noexcept {
    Vec t0 = _mm_unpacklo_epi32(r0, r1);
    Vec t1 = _mm_unpackhi_epi32(r0, r1);
    Vec t2 = _mm_unpacklo_epi32(r2, r3);
    Vec t3 = _mm_unpackhi_epi32(r2, r3);
    r0 = _mm_unpacklo_epi64(t0, t2);
    r1 = _mm_unpackhi_epi64(t0, t2);
    r2 = _mm_unpacklo_epi64(t1, t3);
    r3 = _mm_unpackhi_epi64(t1, t3);
  }

  template <int N>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec rotl_u32(Vec v) noexcept {
    static_assert(N > 0 && N < 32, "Rotation count must be in [1, 31]");
#if defined(__AVX512F__) && defined(__AVX512VL__)
    return _mm_rol_epi32(v, N);
#elif defined(__SSSE3__)
    if constexpr (N == 16) {
      Vec shuf = _mm_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13);
      return _mm_shuffle_epi8(v, shuf);
    } else if constexpr (N == 8) {
      Vec shuf = _mm_setr_epi8(3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14);
      return _mm_shuffle_epi8(v, shuf);
    } else if constexpr (N == 24) {
      Vec shuf = _mm_setr_epi8(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
      return _mm_shuffle_epi8(v, shuf);
    } else {
      return _mm_or_si128(_mm_slli_epi32(v, N), _mm_srli_epi32(v, 32 - N));
    }
#else
    return _mm_or_si128(_mm_slli_epi32(v, N), _mm_srli_epi32(v, 32 - N));
#endif
  }

  template <int I0, int I1, int I2, int I3>
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec shuffle_u32(Vec v) noexcept {
    static_assert(I0 >= 0 && I0 < 4 && I1 >= 0 && I1 < 4 && I2 >= 0 && I2 < 4 && I3 >= 0 && I3 < 4,
                  "Shuffle lane indices must be in [0, 3]");
    return _mm_shuffle_epi32(v, _MM_SHUFFLE(I3, I2, I1, I0));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask movemask(Vec v) noexcept {
    return static_cast<Mask>(_mm_movemask_epi8(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask eq_mask(Vec a, Vec b) noexcept {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
    return static_cast<Mask>(_mm_cmpeq_epi8_mask(a, b));
#else
    return movemask(_mm_cmpeq_epi8(a, b));
#endif
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask neq_mask(Vec a, Vec b) noexcept {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
    return static_cast<Mask>(_mm_cmpneq_epi8_mask(a, b));
#else
    return ~eq_mask(a, b) & 0xFFFF;
#endif
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static bool is_all_zero(Vec v) noexcept {
#ifdef __SSE4_1__
    return _mm_testz_si128(v, v) != 0;
#else
    return eq_mask(v, zero()) == 0xFFFF;
#endif
  }

  // Expands low 4 bits of mask (bit i -> lane i) into 4x 32-bit pixels.
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec expand_bits_u32(std::uint16_t mask,
                                                                           Vec on,
                                                                           Vec off) noexcept {
#if defined(__AVX512F__) && defined(__AVX512VL__)
    return _mm_mask_blend_epi32(static_cast<__mmask8>(mask), off, on);
#else
    Vec v = _mm_set1_epi32(static_cast<int>(mask));
    Vec bits = _mm_setr_epi32(1 << 0, 1 << 1, 1 << 2, 1 << 3);
    Vec eq = _mm_cmpeq_epi32(_mm_and_si128(v, bits), bits);
#ifdef __SSE4_1__
    return _mm_blendv_epi8(off, on, eq);
#else
    return _mm_or_si128(_mm_and_si128(eq, on), _mm_andnot_si128(eq, off));
#endif
#endif
  }

#ifdef __SSE4_2__
  template <int Mode>
  [[nodiscard, gnu::const, gnu::always_inline]] static int pcmpistri(Vec a, Vec b) noexcept {
    return _mm_cmpistri(a, b, Mode);
  }
#endif

#if defined(__AVX512BW__) && defined(__AVX512VL__)
  [[nodiscard, gnu::always_inline]] static Vec load_masked(const void* p, __mmask16 m) noexcept {
    return _mm_maskz_loadu_epi8(m, p);
  }

  [[gnu::always_inline]] static void store_masked(void* p, Vec v, __mmask16 m) noexcept {
    _mm_mask_storeu_epi8(p, m, v);
  }
#endif
};
#endif
}  // namespace KLIB_NAMESPACE::simd::detail

#pragma clang diagnostic pop

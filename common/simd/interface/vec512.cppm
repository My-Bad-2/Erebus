module;

#include <immintrin.h>
#include <macros/compiler.h>

export module erebus.simd:vec512;

import std;
import :vec128;
import erebus.base;

export namespace KLIB_NAMESPACE::simd::detail {
#if defined(__AVX512F__) && defined(__AVX512BW__)
template <>
struct Ops<64> {
  using Vec = __m512i;
  using Mask = std::uint64_t;

  [[nodiscard, gnu::always_inline]] static Vec load(const void* p) noexcept {
    return _mm512_loadu_si512(p);
  }

  [[gnu::always_inline]] static void store(void* p, Vec v) noexcept { _mm512_storeu_si512(p, v); }

  [[nodiscard, gnu::always_inline]] static Vec load_aligned(const void* p) noexcept {
    auto addr = maths::align_down(reinterpret_cast<std::uintptr_t>(p), 64u);
    return _mm512_load_si512(std::assume_aligned<64>(reinterpret_cast<const void*>(addr)));
  }

  [[gnu::always_inline]] static void store_aligned(void* p, Vec v) noexcept {
    _mm512_store_si512(std::assume_aligned<64>(p), v);
  }

  [[gnu::always_inline]] static void stream_store(void* p, Vec v) noexcept {
    _mm512_stream_si512(std::assume_aligned<64>(static_cast<Vec*>(p)), v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec zero() noexcept {
    return _mm512_setzero_si512();
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast(std::uint8_t b) noexcept {
    return _mm512_set1_epi8(static_cast<char>(b));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask eq_mask(Vec a, Vec b) noexcept {
    return static_cast<Mask>(_mm512_cmpeq_epi8_mask(a, b));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask neq_mask(Vec a, Vec b) noexcept {
    return static_cast<Mask>(_mm512_cmpneq_epi8_mask(a, b));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask movemask(Vec v) noexcept {
    return static_cast<Mask>(_mm512_movepi8_mask(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static bool is_all_zero(Vec v) noexcept {
    return _mm512_test_epi8_mask(v, v) == 0;
  }

  [[nodiscard, gnu::always_inline]] static Vec load_masked(const void* p, __mmask64 m) noexcept {
    return _mm512_maskz_loadu_epi8(m, p);
  }

  [[gnu::always_inline]] static void store_masked(void* p, Vec v, __mmask64 m) noexcept {
    _mm512_mask_storeu_epi8(p, m, v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast_u32(std::uint32_t v) noexcept {
    return _mm512_set1_epi32(static_cast<int>(v));
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec expand_bits_u32(std::uint16_t mask,
                                                                           Vec on,
                                                                           Vec off) noexcept {
    return _mm512_mask_blend_epi32(static_cast<__mmask16>(mask), off, on);
  }

#ifdef __AVX512VBMI__
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec permute(Vec idx, Vec table) noexcept {
    return _mm512_permutexvar_epi8(idx, table);
  }
#endif

#ifdef __AVX512BITALG__
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec popcnt_bytes(Vec v) noexcept {
    return _mm512_popcnt_epi8(v);
  }
#endif
};
#endif
}  // namespace KLIB_NAMESPACE::simd::detail

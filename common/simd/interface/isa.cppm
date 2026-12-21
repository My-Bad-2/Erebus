module;

#include <macros/compiler.h>

export module erebus.simd:isa;

import std;

export namespace KLIB_NAMESPACE::simd::isa {
struct Features {
  bool sse2 = false;
  bool ssse3 = false;
  bool sse41 = false;
  bool sse42 = false;
  bool avx = false;
  bool avx2 = false;
  bool bmi1 = false;
  bool bmi2 = false;
  bool avx512 = false;    // AVX-512F + AVX-512BW
  bool avx512vl = false;  // AVX-512BW + AVX-512VL
  bool avx512vbmi = false;
  bool avx512bitalg = false;
  bool movdiri = false;
  bool movdir64b = false;
  bool zen4 = false;
  bool zen5 = false;
};

consteval Features detect() noexcept {
  Features f{};
#ifdef __SSE2__
  f.sse2 = true;
#endif
#ifdef __SSSE3__
  f.ssse3 = true;
#endif
#ifdef __SSE4_1__
  f.sse41 = true;
#endif
#ifdef __SSE4_2__
  f.sse42 = true;
#endif
#ifdef __AVX__
  f.avx = true;
#endif
#ifdef __AVX2__
  f.avx2 = true;
#endif
#ifdef __BMI__
  f.bmi1 = true;
#endif
#ifdef __BMI2__
  f.bmi2 = true;
#endif
#if defined(__AVX512F__) && defined(__AVX512BW__)
  f.avx512 = true;
#endif
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  f.avx512vl = true;
#endif
#ifdef __AVX512VBMI__
  f.avx512vbmi = true;
#endif
#ifdef __AVX512BITALG__
  f.avx512bitalg = true;
#endif
#ifdef __MOVDIRI__
  f.movdiri = true;
#endif
#ifdef __MOVDIR64B__
  f.movdir64b = true;
#endif
#ifdef __znver4__
  f.zen4 = true;
#endif
#ifdef __znver5__
  f.zen5 = true;
#endif
  return f;
}

inline constexpr Features kCurrent = detect();

struct Tuning {
  std::size_t vec_width = kCurrent.avx512 ? 64 : (kCurrent.avx2 ? 32 : (kCurrent.sse2 ? 16 : 8));
  bool native_512bit = kCurrent.zen5;
  bool fast_short_rep = kCurrent.zen4 || kCurrent.zen5;
  std::size_t unroll_bytes = kCurrent.zen5 ? 256 : (kCurrent.avx512 ? 128 : vec_width * 4);
  std::size_t nt_threshold = kCurrent.zen5 ? (512 * 1024) : (256 * 1024);
};

inline constexpr Tuning kTuning{};
}  // namespace KLIB_NAMESPACE::simd::isa
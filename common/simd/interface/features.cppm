module;

#include <macros/compiler.h>

export module erebus.simd:features;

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
  bool avx512 = false;
  bool avx512vl = false;
  bool avx512vbmi = false;
  bool avx512bitalg = false;
  bool movdiri = false;
  bool movdir64b = false;
  bool zen4 = false;
  bool zen5 = false;
  bool aes = false;
  bool pclmul = false;
  bool vaes = false;
  bool vpclmul = false;
  bool sha_ni = false;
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
#ifdef __AES__
  f.aes = true;
#endif
#ifdef __PCLMUL__
  f.pclmul = true;
#endif
#ifdef __VAES__
  f.vaes = true;
#endif
#ifdef __VPCLMULQDQ__
  f.vpclmul = true;
#endif
#ifdef __SHA__
  f.sha_ni = true;
#endif
  return f;
}

inline constexpr Features kCurrent = detect();

#ifdef __SSE2__
inline constexpr bool kSimdCompiled = true;
#else
inline constexpr bool kSimdCompiled = false;
#endif

struct Tuning {
  std::size_t vec_width = kCurrent.avx512 ? 64 : (kCurrent.avx2 ? 32 : (kCurrent.sse2 ? 16 : 8));
  bool native_512bit = kCurrent.zen5;
  bool fast_short_rep = kCurrent.zen4 || kCurrent.zen5;
  std::size_t unroll_bytes = kCurrent.zen5 ? 256 : (kCurrent.avx512 ? 128 : vec_width * 4);
  std::size_t nt_threshold = kCurrent.zen5 ? (512 * 1024) : (256 * 1024);
};

inline constexpr Tuning kTuning{};

enum class FeatureBit : std::uint32_t {
  None = 0,
  Sse2 = 1u << 0,
  Ssse3 = 1u << 1,
  Sse41 = 1u << 2,
  Sse42 = 1u << 3,
  Avx = 1u << 4,
  Avx2 = 1u << 5,
  Bmi1 = 1u << 6,
  Bmi2 = 1u << 7,
  Avx512 = 1u << 8,
  Avx512Vl = 1u << 9,
  Aes = 1u << 10,
  Pclmul = 1u << 11,
  Vaes = 1u << 12,
  Vpclmul = 1u << 13,
  ShaNi = 1u << 14,
};

[[nodiscard]] constexpr std::uint32_t bit(FeatureBit f) noexcept {
  return static_cast<std::uint32_t>(f);
}
}  // namespace KLIB_NAMESPACE::simd::isa

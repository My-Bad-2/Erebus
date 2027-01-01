module;

#include <macros/compiler.h>

export module erebus.simd:runtime;

import std;
import :features;

export namespace KLIB_NAMESPACE::simd::isa {
namespace detail {
inline constexpr std::uint32_t kCacheInitFlag = 1u << 31;

#ifdef __SSE2__
inline void cpuid(std::uint32_t leaf, std::uint32_t subleaf, std::uint32_t& eax, std::uint32_t& ebx,
                  std::uint32_t& ecx, std::uint32_t& edx) noexcept {
  asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(leaf), "c"(subleaf));
}

// Inline asm avoids requiring -mxsave for _xgetbv on x86-64-v2 baseline targets.
// Callers must verify CPUID leaf 1 ECX bit 27 (OSXSAVE) is set first.
inline std::uint64_t xgetbv0() noexcept {
  std::uint32_t eax = 0;
  std::uint32_t edx = 0;
  asm volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
  return (static_cast<std::uint64_t>(edx) << 32) | eax;
}

[[nodiscard]] inline std::uint32_t probe_hw_mask() noexcept {
  std::uint32_t eax = 0;
  std::uint32_t ebx = 0;
  std::uint32_t ecx = 0;
  std::uint32_t edx = 0;
  cpuid(0, 0, eax, ebx, ecx, edx);
  std::uint32_t max_leaf = eax;
  if (max_leaf < 1) {
    return 0;
  }

  std::uint32_t mask = 0;
  bool os_avx = false;
  bool os_avx512 = false;

  cpuid(1, 0, eax, ebx, ecx, edx);
  if ((edx & (1u << 26)) != 0) mask |= bit(FeatureBit::Sse2);
  if ((ecx & (1u << 1)) != 0) mask |= bit(FeatureBit::Pclmul);
  if ((ecx & (1u << 9)) != 0) mask |= bit(FeatureBit::Ssse3);
  if ((ecx & (1u << 19)) != 0) mask |= bit(FeatureBit::Sse41);
  if ((ecx & (1u << 20)) != 0) mask |= bit(FeatureBit::Sse42);
  if ((ecx & (1u << 25)) != 0) mask |= bit(FeatureBit::Aes);

  // XCR0 bits [2:1] = XMM + YMM; bits [7:5] = opmask + ZMM_Hi256 + Hi16_ZMM.
  bool osxsave = (ecx & (1u << 27)) != 0;
  if (osxsave) {
    std::uint64_t xcr0 = xgetbv0();
    os_avx = (xcr0 & 0x6ul) == 0x6ul;
    os_avx512 = (xcr0 & 0xE6ul) == 0xE6ul;
  }

  if (os_avx && (ecx & (1u << 28)) != 0) {
    mask |= bit(FeatureBit::Avx);
  }

  if (max_leaf >= 7) {
    cpuid(7, 0, eax, ebx, ecx, edx);
    if ((ebx & (1u << 3)) != 0) mask |= bit(FeatureBit::Bmi1);
    if (os_avx && (ebx & (1u << 5)) != 0) mask |= bit(FeatureBit::Avx2);
    if ((ebx & (1u << 8)) != 0) mask |= bit(FeatureBit::Bmi2);
    if ((ebx & (1u << 29)) != 0) mask |= bit(FeatureBit::ShaNi);
    if (os_avx512 && (ebx & (1u << 16)) != 0 && (ebx & (1u << 30)) != 0) {
      mask |= bit(FeatureBit::Avx512);
    }
    if (os_avx512 && (ebx & (1u << 30)) != 0 && (ebx & (1u << 31)) != 0) {
      mask |= bit(FeatureBit::Avx512Vl);
    }
    if (os_avx && (ecx & (1u << 9)) != 0) mask |= bit(FeatureBit::Vaes);
    if (os_avx && (ecx & (1u << 10)) != 0) mask |= bit(FeatureBit::Vpclmul);
  }

  return mask;
}
#else
[[nodiscard]] constexpr std::uint32_t probe_hw_mask() noexcept { return 0; }
#endif

// Constant-initialized atomic avoids guarded statics under -fno-threadsafe-statics.
inline std::atomic<std::uint32_t> g_hw_cache{0};
inline std::atomic<std::uint32_t> g_test_mask{~0u};
}  // namespace detail

[[nodiscard]] inline std::uint32_t hw_mask() noexcept {
  if constexpr (!kSimdCompiled) {
    return 0;
  } else {
    std::uint32_t cached = detail::g_hw_cache.load(std::memory_order_relaxed);
    if ((cached & detail::kCacheInitFlag) == 0) [[unlikely]] {
      std::uint32_t probed = detail::probe_hw_mask();
      cached = probed | detail::kCacheInitFlag;
      detail::g_hw_cache.store(cached, std::memory_order_relaxed);
    }

    return cached & ~detail::kCacheInitFlag;
  }
}

[[nodiscard]] inline std::uint32_t runtime_mask() noexcept {
  if constexpr (!kSimdCompiled) {
    return 0;
  } else {
    return hw_mask() & detail::g_test_mask.load(std::memory_order_relaxed);
  }
}

[[nodiscard]] inline bool has_runtime(FeatureBit f) noexcept {
  return (runtime_mask() & bit(f)) != 0;
}

[[nodiscard]] inline bool has_runtime_all(std::uint32_t required) noexcept {
  return (runtime_mask() & required) == required;
}

// Masks down runtime_mask() for differential tests; never enables absent hardware features.
class ScopedRuntimeMask {
  std::uint32_t m_prev;

 public:
  explicit ScopedRuntimeMask(std::uint32_t allow_mask) noexcept
      : m_prev{detail::g_test_mask.exchange(allow_mask, std::memory_order_relaxed)} {}

  ~ScopedRuntimeMask() noexcept { detail::g_test_mask.store(m_prev, std::memory_order_relaxed); }

  ScopedRuntimeMask(const ScopedRuntimeMask&) = delete;
  ScopedRuntimeMask& operator=(const ScopedRuntimeMask&) = delete;
};
}  // namespace KLIB_NAMESPACE::simd::isa

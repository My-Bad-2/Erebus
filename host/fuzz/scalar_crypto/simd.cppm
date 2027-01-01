module;

#include <macros/compiler.h>

export module erebus.simd;

import std;

// Host differential shim: forces common/crypto (klib namespace) onto its pure scalar backends.
export namespace KLIB_NAMESPACE::simd {
namespace isa {
inline constexpr bool kSimdCompiled = false;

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

[[nodiscard]] constexpr std::uint32_t hw_mask() noexcept { return 0; }
[[nodiscard]] constexpr std::uint32_t runtime_mask() noexcept { return 0; }
[[nodiscard]] constexpr bool has_runtime(FeatureBit) noexcept { return false; }
[[nodiscard]] constexpr bool has_runtime_all(std::uint32_t) noexcept { return false; }
}  // namespace isa

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] inline T ct_barrier(T v) noexcept {
  asm volatile("" : "+r"(v));
  return v;
}

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] inline T ct_is_zero_mask(T x) noexcept {
  T nz = (x | static_cast<T>(T{0} - x)) >> (sizeof(T) * 8 - 1);
  return ct_barrier(static_cast<T>(nz - T{1}));
}

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] inline T ct_eq_mask(T a, T b) noexcept {
  return ct_is_zero_mask(static_cast<T>(a ^ b));
}

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] inline T ct_select(T mask, T when_true, T when_false) noexcept {
  T m = ct_barrier(mask);
  return static_cast<T>((when_true & m) | (when_false & static_cast<T>(~m)));
}

[[nodiscard]] inline bool ct_mem_eq(std::span<const std::byte> a,
                                    std::span<const std::byte> b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }

  std::uint8_t diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
    diff = ct_barrier(diff);
  }

  return ct_barrier(diff) == 0;
}

[[gnu::always_inline]] inline void secure_wipe(std::span<std::byte> bytes) noexcept {
  if (bytes.empty()) {
    return;
  }

  volatile std::byte* dst = bytes.data();
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    dst[i] = std::byte{0};
  }

  asm volatile("" : : "r"(bytes.data()) : "memory");
}

template <typename T, std::size_t N>
  requires(!std::is_const_v<T> && std::is_trivially_copyable_v<T>)
[[gnu::always_inline]] inline void secure_wipe(std::span<T, N> items) noexcept {
  secure_wipe(std::span<std::byte>{std::as_writable_bytes(items)});
}

template <typename T>
  requires(!std::is_const_v<T> && !std::is_pointer_v<T> && std::is_trivially_copyable_v<T>)
[[gnu::always_inline]] inline void secure_wipe(T& object) noexcept {
  secure_wipe(std::span<std::byte>{std::as_writable_bytes(std::span{&object, 1})});
}

template <std::size_t Width, typename SimdFn, typename ScalarFn>
[[gnu::always_inline]] decltype(auto) dispatch(SimdFn&&, ScalarFn&& scalar_fn) noexcept {
  return std::forward<ScalarFn>(scalar_fn)();
}
}  // namespace KLIB_NAMESPACE::simd

#pragma once

#include <array>
#include <bit>
#include <concepts>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

#include "simd/arch_x86.hpp"
#include "simd/isa.hpp"

namespace KLIB_NAMESPACE::simd {
template <typename T>
  requires std::is_trivially_copyable_v<T>
[[nodiscard, gnu::always_inline]] T load(const void* ptr) noexcept {
  T val;
  __builtin_memcpy(&val, ptr, sizeof(T));
  return val;
}

template <typename T>
  requires std::is_trivially_copyable_v<T>
[[gnu::always_inline]] void store(void* ptr, const T& val) noexcept {
  __builtin_memcpy(ptr, &val, sizeof(T));
}

template <typename T>
  requires std::is_trivially_copyable_v<T>
[[nodiscard, gnu::always_inline]] T load_aligned(const void* ptr) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(ptr) & ~(sizeof(T) - 1);
  return *std::assume_aligned<sizeof(T)>(reinterpret_cast<const T*>(addr));
}

template <typename T>
  requires std::is_trivially_copyable_v<T>
[[gnu::always_inline]] void store_aligned(void* ptr, const T& val) noexcept {
  *std::assume_aligned<sizeof(T)>(static_cast<T*>(ptr)) = val;
}

template <int Locality = 3>
[[gnu::always_inline]] void prefetch_read(const void* ptr) noexcept {
  static_assert(Locality >= 0 && Locality <= 3, "Locality must be between 0 and 3");
  __builtin_prefetch(ptr, 0, Locality);
}

template <int Locality = 3>
[[gnu::always_inline]] void prefetch_write(const void* ptr) noexcept {
  static_assert(Locality >= 0 && Locality <= 3, "Locality must be between 0 and 3");
  __builtin_prefetch(ptr, 1, Locality);
}

[[gnu::always_inline]] inline void sfence() noexcept { asm volatile("sfence" ::: "memory"); }
[[gnu::always_inline]] inline void vzeroupper() noexcept {
#ifdef __AVX__
  _mm256_zeroupper();
#endif
}

[[gnu::always_inline]] inline void rep_movsb(void* dest, const void* src,
                                             std::size_t count) noexcept {
  asm volatile("rep movsb" : "+D"(dest), "+S"(src), "+c"(count) : : "memory");
}

[[gnu::always_inline]] inline void rep_stosb(void* dest, std::uint8_t val,
                                             std::size_t count) noexcept {
  asm volatile("rep stosb" : "+D"(dest), "+c"(count) : "a"(val) : "memory");
}

#ifdef __MOVDIRI__
[[gnu::always_inline]] inline void direct_store64(void* dest, std::uint64_t val) noexcept {
  _directstoreu_u64(dest, val);
}
#endif

#ifdef __MOVDIR64B__
[[gnu::always_inline]] inline void direct_copy64b(void* dest, const void* src) noexcept {
  _movdir64b(std::assume_aligned<64>(dest), src);
}
#endif

// SWAR, BMI1/BMI2, and chunk helpers
template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr T has_zero_byte(T v) noexcept {
  constexpr T ones = static_cast<T>(~T{0}) / 0xFF;
  constexpr T highs = static_cast<T>(ones << 7);
  return static_cast<T>((v - ones) & ~v & highs);
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t zero_bytes(
    std::uint64_t v) noexcept {
  constexpr std::uint64_t lows = 0x7F7F'7F7F'7F7F'7F7Ful;
  return ~(((v & lows) + lows) | v | lows);
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t broadcast_byte(
    std::uint8_t c) noexcept {
  return std::uint64_t{c} * 0x0101'0101'0101'0101ul;
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t low_bits(
    std::uint32_t n) noexcept {
#ifdef __BMI2__
  if !consteval {
    return _bzhi_u64(~std::uint64_t{0}, n);
  }
#endif
  return n >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << n) - 1;
}

[[nodiscard, gnu::const, gnu::always_inline]] constexpr std::uint64_t low_bytes(
    std::uint32_t n) noexcept {
  return low_bits(n * 8);
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr unsigned first_set_bit(T mask) noexcept {
  return static_cast<unsigned>(std::countr_zero(mask));
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr T clear_lowest_bit(T mask) noexcept {
  return static_cast<T>(mask & (mask - 1));
}

[[nodiscard, gnu::always_inline]] inline std::uint32_t word_offset(const void* ptr) noexcept {
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr) & 7);
}

template <typename T>
[[gnu::always_inline]] void copy_chunk(std::uintptr_t dest, std::uintptr_t src,
                                       std::size_t offset) noexcept {
  store<T>(reinterpret_cast<void*>(dest + offset),
           load<T>(reinterpret_cast<const void*>(src + offset)));
}

template <typename T, typename... Offsets>
[[gnu::always_inline]] void transfer(std::uintptr_t dest, std::uintptr_t src,
                                     Offsets... offsets) noexcept {
  const std::array<T, sizeof...(Offsets)> snap{
      load<T>(reinterpret_cast<const void*>(src + static_cast<std::size_t>(offsets)))...};
  [&]<std::size_t... I>(std::index_sequence<I...>) {
    (store<T>(reinterpret_cast<void*>(dest + static_cast<std::size_t>(offsets)), snap[I]), ...);
  }(std::index_sequence_for<Offsets...>{});
}

template <std::unsigned_integral T>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr int diff_bytes(T v1, T v2) noexcept {
  if constexpr (sizeof(T) == 1) {
    return static_cast<int>(v1) - static_cast<int>(v2);
  } else {
    return std::byteswap(v1) < std::byteswap(v2) ? -1 : 1;
  }
}

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] int check_chunk(std::uintptr_t p1, std::uintptr_t p2,
                                                  std::size_t offset) noexcept {
  const auto v1 = load<T>(reinterpret_cast<const void*>(p1 + offset));
  const auto v2 = load<T>(reinterpret_cast<const void*>(p2 + offset));
  return v1 == v2 ? 0 : diff_bytes(v1, v2);
}

// Generic SIMD accessor
template <std::size_t N>
  requires requires { typename detail::ArchOps<N>::Vec; }
struct Simd : detail::ArchOps<N> {
  using Ops = detail::ArchOps<N>;
  using Vec = typename Ops::Vec;
  using Mask = typename Ops::Mask;
  static constexpr std::size_t kWidth = N;

  [[nodiscard, gnu::const, gnu::always_inline]] static Mask zero_mask(Vec v) noexcept {
    return Ops::eq_mask(v, Ops::zero());
  }

  [[gnu::always_inline]] static void copy(std::uintptr_t d, std::uintptr_t s,
                                          std::size_t off) noexcept {
    Ops::store(reinterpret_cast<void*>(d + off), Ops::load(reinterpret_cast<const void*>(s + off)));
  }

  [[gnu::always_inline]] static void store_at(std::uintptr_t d, std::size_t off, Vec v) noexcept {
    Ops::store(reinterpret_cast<void*>(d + off), v);
  }

  template <typename... Offsets>
  [[gnu::always_inline]] static void transfer(std::uintptr_t d, std::uintptr_t s,
                                              Offsets... offs) noexcept {
    const std::array<Vec, sizeof...(Offsets)> snap{
        Ops::load(reinterpret_cast<const void*>(s + static_cast<std::size_t>(offs)))...};

    [&]<std::size_t... I>(std::index_sequence<I...>) {
      (Ops::store(reinterpret_cast<void*>(d + static_cast<std::size_t>(offs)), snap[I]), ...);
    }(std::index_sequence_for<Offsets...>{});
  }

  template <typename M>
    requires requires(void* p, Vec v, M m) { Ops::store_masked(p, v, m); }
  [[gnu::always_inline]] static void copy_masked(std::uintptr_t d, std::uintptr_t s,
                                                 std::size_t off, M m) noexcept {
    Ops::store_masked(reinterpret_cast<void*>(d + off),
                      Ops::load_masked(reinterpret_cast<const void*>(s + off), m), m);
  }

  template <typename M>
    requires requires(void* p, Vec v, M m) { Ops::store_masked(p, v, m); }
  [[gnu::always_inline]] static void store_masked_at(std::uintptr_t d, std::size_t off, Vec v,
                                                     M m) noexcept {
    Ops::store_masked(reinterpret_cast<void*>(d + off), v, m);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec broadcast_u32(std::uint32_t v) noexcept {
    return Ops::broadcast_u32(v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec expand_bits_u32(std::uint16_t mask,
                                                                           Vec on,
                                                                           Vec off) noexcept {
    return Ops::expand_bits_u32(mask, on, off);
  }

  template <int Shift>
    requires(N == 16)
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec rotr_u32(Vec v) noexcept {
    static_assert(Shift > 0 && Shift < 32, "Rotation count must be in [1, 31]");
    return Ops::template rotl_u32<32 - Shift>(v);
  }

  template <int Shift>
    requires(N == 16)
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec rotate_lanes_u32(Vec v) noexcept {
    constexpr int s = ((Shift % 4) + 4) % 4;
    return Ops::template shuffle_u32<(0 + s) & 3, (1 + s) & 3, (2 + s) & 3, (3 + s) & 3>(v);
  }

  [[gnu::always_inline]] static void xor_store(void* p, Vec v) noexcept
    requires requires(Vec a, Vec b) { Ops::bit_xor(a, b); }
  {
    Ops::store(p, Ops::bit_xor(Ops::load(p), v));
  }
};

template <std::size_t Width, typename SimdFn, typename ScalarFn>
[[gnu::always_inline]] decltype(auto) dispatch(SimdFn&& simd_fn, ScalarFn&& scalar_fn) noexcept {
  if constexpr (isa::kTuning.vec_width >= Width) {
    return std::forward<SimdFn>(simd_fn).template operator()<Simd<Width>>();
  } else {
    return std::forward<ScalarFn>(scalar_fn)();
  }
}

#ifdef __SSE2__
using NativeSimd = Simd<isa::kTuning.vec_width>;
#endif
}  // namespace KLIB_NAMESPACE::simd
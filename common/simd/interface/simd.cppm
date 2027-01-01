module;

#include <macros/compiler.h>

export module erebus.simd;

import std;
export import :features;
export import :runtime;
export import :ct;
export import :swar;
export import :memory;
export import :vec128;
export import :vec256;
export import :vec512;
export import :aes;
export import :polyval;

export namespace KLIB_NAMESPACE::simd {
template <std::size_t N>
  requires requires { typename detail::Ops<N>::Vec; }
struct Simd : detail::Ops<N> {
  using Ops = detail::Ops<N>;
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
    std::array<Vec, sizeof...(Offsets)> snap{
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
  [[nodiscard, gnu::const, gnu::always_inline]] static Vec rotr_u64(Vec v) noexcept {
    static_assert(Shift > 0 && Shift < 64, "Rotation count must be in [1, 63]");
    return Ops::template rotr_u64<Shift>(v);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec add_u64(Vec a, Vec b) noexcept
    requires requires { Ops::add_u64(a, b); }
  {
    return Ops::add_u64(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_and(Vec a, Vec b) noexcept
    requires requires { Ops::bit_and(a, b); }
  {
    return Ops::bit_and(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_or(Vec a, Vec b) noexcept
    requires requires { Ops::bit_or(a, b); }
  {
    return Ops::bit_or(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec bit_andnot(Vec a, Vec b) noexcept
    requires requires { Ops::bit_andnot(a, b); }
  {
    return Ops::bit_andnot(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec unpacklo_u64(Vec a, Vec b) noexcept
    requires requires { Ops::unpacklo_u64(a, b); }
  {
    return Ops::unpacklo_u64(a, b);
  }

  [[nodiscard, gnu::const, gnu::always_inline]] static Vec unpackhi_u64(Vec a, Vec b) noexcept
    requires requires { Ops::unpackhi_u64(a, b); }
  {
    return Ops::unpackhi_u64(a, b);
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

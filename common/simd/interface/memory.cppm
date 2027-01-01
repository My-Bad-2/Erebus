module;

#include <macros/compiler.h>

export module erebus.simd:memory;

import std;
import :swar;

export namespace KLIB_NAMESPACE::simd {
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
  auto addr = reinterpret_cast<std::uintptr_t>(ptr) & ~(sizeof(T) - 1);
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
  __builtin_ia32_vzeroupper();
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
  __builtin_ia32_directstore_u64(static_cast<unsigned long*>(dest), val);
}
#endif

#ifdef __MOVDIR64B__
[[gnu::always_inline]] inline void direct_copy64b(void* dest, const void* src) noexcept {
  __builtin_ia32_movdir64b(std::assume_aligned<64>(dest), src);
}
#endif

template <typename T>
[[gnu::always_inline]] void copy_chunk(std::uintptr_t dest, std::uintptr_t src,
                                       std::size_t offset) noexcept {
  store<T>(reinterpret_cast<void*>(dest + offset),
           load<T>(reinterpret_cast<const void*>(src + offset)));
}

template <typename T, typename... Offsets>
[[gnu::always_inline]] void transfer(std::uintptr_t dest, std::uintptr_t src,
                                     Offsets... offsets) noexcept {
  std::array<T, sizeof...(Offsets)> snap{
      load<T>(reinterpret_cast<const void*>(src + static_cast<std::size_t>(offsets)))...};
  [&]<std::size_t... I>(std::index_sequence<I...>) {
    (store<T>(reinterpret_cast<void*>(dest + static_cast<std::size_t>(offsets)), snap[I]), ...);
  }(std::index_sequence_for<Offsets...>{});
}

template <std::unsigned_integral T>
[[nodiscard, gnu::always_inline]] int check_chunk(std::uintptr_t p1, std::uintptr_t p2,
                                                  std::size_t offset) noexcept {
  auto v1 = load<T>(reinterpret_cast<const void*>(p1 + offset));
  auto v2 = load<T>(reinterpret_cast<const void*>(p2 + offset));
  return v1 == v2 ? 0 : diff_bytes(v1, v2);
}
}  // namespace KLIB_NAMESPACE::simd

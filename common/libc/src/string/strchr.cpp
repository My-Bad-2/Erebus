#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "simd/simd.hpp"

namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace maths = KLIB_NAMESPACE::maths;
template <std::unsigned_integral Mask>
[[nodiscard, gnu::const, gnu::always_inline]] constexpr unsigned last_set_bit(Mask m) noexcept {
  return static_cast<unsigned>(sizeof(Mask) * 8 - 1) - static_cast<unsigned>(std::countl_zero(m));
}

template <std::unsigned_integral Mask>
[[nodiscard, gnu::always_inline]] char* resolve_strchr(std::uintptr_t base, Mask hit,
                                                       Mask end) noexcept {
  const auto hit_bit = simd::first_set_bit(hit);
  return hit_bit <= simd::first_set_bit(end) ? reinterpret_cast<char*>(base + hit_bit) : nullptr;
}

[[nodiscard, gnu::always_inline]] char* byte_at(std::uintptr_t word, unsigned bit) noexcept {
  return reinterpret_cast<char*>(word + (bit / 8));
}

template <std::size_t W>
[[nodiscard]] char* strchr_simd(const char* str, std::uint8_t byte) noexcept {
  using S = simd::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  const auto pattern = S::broadcast(byte);
  const auto base = reinterpret_cast<std::uintptr_t>(str);
  const auto misalign = static_cast<std::uint32_t>(base & (W - 1));
  auto addr = maths::align_down(base, W);

  {
    const auto v0 = S::load_aligned(reinterpret_cast<const void*>(addr));
    const auto hit = S::eq_mask(v0, pattern) >> misalign;
    const auto end = S::zero_mask(v0) >> misalign;
    if ((hit | end) != 0) {
      return resolve_strchr(base, hit, end);
    }
  }

  addr += W;

  // Align to `kStride` so the main loop loads can never cross a page boundary past the null
  // terminator.
  while ((addr & (kStride - 1)) != 0) {
    const auto v = S::load_aligned(reinterpret_cast<const void*>(addr));
    const auto hit = S::eq_mask(v, pattern);
    const auto end = S::zero_mask(v);
    if ((hit | end) != 0) {
      return resolve_strchr(addr, hit, end);
    }

    addr += W;
  }

  for (;; addr += kStride) {
    const std::array v = {
        S::load_aligned(reinterpret_cast<const void*>(addr + 0 * W)),
        S::load_aligned(reinterpret_cast<const void*>(addr + 1 * W)),
        S::load_aligned(reinterpret_cast<const void*>(addr + 2 * W)),
        S::load_aligned(reinterpret_cast<const void*>(addr + 3 * W)),
    };
    const std::array any = {
        S::eq_mask(v[0], pattern) | S::zero_mask(v[0]),
        S::eq_mask(v[1], pattern) | S::zero_mask(v[1]),
        S::eq_mask(v[2], pattern) | S::zero_mask(v[2]),
        S::eq_mask(v[3], pattern) | S::zero_mask(v[3]),
    };

    if (((any[0] | any[1]) | (any[2] | any[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (any[i] != 0) {
          return resolve_strchr(addr + i * W, S::eq_mask(v[i], pattern), S::zero_mask(v[i]));
        }
      }
    }
  }
}

[[nodiscard]] char* strchr_scalar(const char* str, std::uint8_t byte) noexcept {
  using simd::has_zero_byte;

  const auto pattern = simd::broadcast_byte(byte);
  auto word = maths::align_down(reinterpret_cast<std::uintptr_t>(str), 8u);

  const auto garbage = simd::low_bytes(simd::word_offset(str));
  auto w = simd::load_aligned<std::uint64_t>(str);
  auto hit = has_zero_byte((w ^ pattern) | garbage);
  auto end = has_zero_byte(w | garbage);

  while ((hit | end) == 0) {
    word += 8;
    w = simd::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(word));
    hit = has_zero_byte(w ^ pattern);
    end = has_zero_byte(w);
  }

  const auto hit_bit = simd::first_set_bit(hit);
  return hit_bit <= simd::first_set_bit(end) ? byte_at(word, hit_bit) : nullptr;
}

template <std::size_t W>
[[nodiscard]] char* strrchr_simd(const char* str, std::uint8_t byte) noexcept {
  using S = simd::Simd<W>;
  using Mask = typename S::Mask;

  const auto pattern = S::broadcast(byte);
  const auto base = reinterpret_cast<std::uintptr_t>(str);
  const auto misalign = static_cast<std::uint32_t>(base & (W - 1));
  auto addr = maths::align_down(base, W);
  const Mask valid = ~Mask{0} << misalign;

  const auto v0 = S::load_aligned(reinterpret_cast<const void*>(addr));
  Mask hit = S::eq_mask(v0, pattern) & valid;
  Mask end = S::zero_mask(v0) & valid;

  std::uintptr_t last_addr = 0;
  Mask last_hit = 0;

  while (end == 0) {
    if (hit != 0) {
      last_addr = addr;
      last_hit = hit;
    }
    addr += W;
    const auto v = S::load_aligned(reinterpret_cast<const void*>(addr));
    hit = S::eq_mask(v, pattern);
    end = S::zero_mask(v);
  }

  // Mask all lanes up to and including the null terminator (lowers to `blsmsk` on BMI1).
  hit &= end ^ (end - 1);
  if (hit != 0) {
    return reinterpret_cast<char*>(addr + last_set_bit(hit));
  }

  return last_hit != 0 ? reinterpret_cast<char*>(last_addr + last_set_bit(last_hit)) : nullptr;
}

[[nodiscard]] char* strrchr_scalar(const char* str, std::uint8_t byte) noexcept {
  using simd::has_zero_byte;
  using simd::zero_bytes;

  const auto pattern = simd::broadcast_byte(byte);
  auto word = maths::align_down(reinterpret_cast<std::uintptr_t>(str), 8u);

  const auto valid = ~simd::low_bytes(simd::word_offset(str));
  auto w = simd::load_aligned<std::uint64_t>(str);
  auto hit = zero_bytes(w ^ pattern) & valid;
  auto end = zero_bytes(w) & valid;

  std::uintptr_t last_word = 0;
  std::uint64_t last_hit = 0;

  while (end == 0) {
    if (hit != 0) {
      last_word = word;
      last_hit = hit;
    }

    word += 8;
    w = simd::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(word));
    // Cheap filter avoids exact `zero_bytes()` calculation on non-matching words.
    while ((has_zero_byte(w ^ pattern) | has_zero_byte(w)) == 0) {
      word += 8;
      w = simd::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(word));
    }

    hit = zero_bytes(w ^ pattern);
    end = zero_bytes(w);
  }

  hit &= end ^ (end - 1);
  if (hit != 0) {
    return byte_at(word, last_set_bit(hit));
  }

  return last_hit != 0 ? byte_at(last_word, last_set_bit(last_hit)) : nullptr;
}
}  // namespace

extern "C" {
char* strchr(const char* str, int ch) noexcept {
  const auto byte = static_cast<std::uint8_t>(ch);
  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    return strchr_simd<simd::isa::kTuning.vec_width>(str, byte);
  } else {
    return strchr_scalar(str, byte);
  }
}

char* strrchr(const char* str, int ch) noexcept {
  const auto byte = static_cast<std::uint8_t>(ch);
  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    return strrchr_simd<simd::isa::kTuning.vec_width>(str, byte);
  } else {
    return strrchr_scalar(str, byte);
  }
}
}  // extern "C"

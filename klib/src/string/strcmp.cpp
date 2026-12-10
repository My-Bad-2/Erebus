#include <concepts>
#include <cstddef>
#include <cstdint>

#include "../include/string.hpp"

namespace KLIB_NAMESPACE {
namespace {
[[nodiscard, gnu::always_inline]] std::size_t page_safe_bytes(std::uintptr_t p1,
                                                              std::uintptr_t p2) noexcept {
  const std::size_t off1 = p1 & 4095;
  const std::size_t off2 = p2 & 4095;
  return 4096 - (off1 > off2 ? off1 : off2);
}

[[nodiscard, gnu::always_inline]] int diff_at(std::uintptr_t p1, std::uintptr_t p2,
                                              std::size_t offset) noexcept {
  const auto c1 = *reinterpret_cast<const std::uint8_t*>(p1 + offset);
  const auto c2 = *reinterpret_cast<const std::uint8_t*>(p2 + offset);
  return static_cast<int>(c1) - static_cast<int>(c2);
}

// Called only when (neq | nul) != 0. Since first_set_bit(0) == bit_width,
// `first_set_bit(nul) < first_set_bit(neq)` covers both `neq == 0` and earlier null.
template <std::unsigned_integral Mask>
[[nodiscard, gnu::always_inline]] int resolve_simd_diff(std::uintptr_t p1, std::uintptr_t p2,
                                                        Mask neq, Mask nul) noexcept {
  const auto neq_idx = string::first_set_bit(neq);
  return string::first_set_bit(nul) < neq_idx ? 0 : diff_at(p1, p2, neq_idx);
}

[[nodiscard, gnu::always_inline]] int resolve_scalar_diff(std::uint64_t v1, std::uint64_t v2,
                                                          std::uint64_t diff,
                                                          std::uint64_t nulls) noexcept {
  const auto diff_byte = string::first_set_bit(diff) & ~7u;
  const auto nul_byte = string::first_set_bit(nulls) & ~7u;
  return nul_byte < diff_byte ? 0 : string::diff_bytes(v1, v2);
}

// Compares up to `n` bytes, advancing p1/p2. Returns true if a mismatch or '\0' ended comparison.
[[nodiscard, gnu::always_inline]] bool compare_bytes(std::uintptr_t& p1, std::uintptr_t& p2,
                                                     std::size_t n, int& out) noexcept {
  for (; n > 0; --n, ++p1, ++p2) {
    const auto c1 = *reinterpret_cast<const std::uint8_t*>(p1);
    const auto c2 = *reinterpret_cast<const std::uint8_t*>(p2);
    if (c1 != c2 || c1 == '\0') {
      out = static_cast<int>(c1) - static_cast<int>(c2);
      return true;
    }
  }

  return false;
}

template <std::size_t W>
[[nodiscard]] int strncmp_simd(std::uintptr_t p1, std::uintptr_t p2, std::size_t count) noexcept {
  using S = string::Simd<W>;

  while (count >= W) {
    const std::size_t safe = page_safe_bytes(p1, p2);
    std::size_t chunk = count < safe ? count : safe;

    while (chunk >= W) {
      const auto v1 = S::load(reinterpret_cast<const void*>(p1));
      const auto v2 = S::load(reinterpret_cast<const void*>(p2));
      const auto neq = S::neq_mask(v1, v2);
      const auto nul = S::zero_mask(v1);
      if ((neq | nul) != 0) [[unlikely]] {
        return resolve_simd_diff(p1, p2, neq, nul);
      }

      p1 += W;
      p2 += W;
      count -= W;
      chunk -= W;
    }

    if (count < W) {
      break;
    }

    const std::size_t step = page_safe_bytes(p1, p2);
    const std::size_t n = count < step ? count : step;
    int out = 0;
    if (compare_bytes(p1, p2, n, out)) {
      return out;
    }

    count -= n;
  }

  if (count == 0) {
    return 0;
  }

  if constexpr (string::isa::kCurrent.avx512) {
    const auto valid = string::low_bits(static_cast<std::uint32_t>(count));
    const auto v1 = S::load_masked(reinterpret_cast<const void*>(p1), valid);
    const auto v2 = S::load_masked(reinterpret_cast<const void*>(p2), valid);
    const auto neq = S::neq_mask(v1, v2);
    const auto nul = S::zero_mask(v1) & valid;
    return (neq | nul) == 0 ? 0 : resolve_simd_diff(p1, p2, neq, nul);
  }

  // Drain 8-byte chunks
  while (count >= 8 && page_safe_bytes(p1, p2) >= 8) {
    const auto v1 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p1));
    const auto v2 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p2));
    const auto diff = v1 ^ v2;
    const auto nulls = string::has_zero_byte(v1);
    if ((diff | nulls) != 0) {
      return resolve_scalar_diff(v1, v2, diff, nulls);
    }

    p1 += 8;
    p2 += 8;
    count -= 8;
  }

  int out = 0;
  return compare_bytes(p1, p2, count, out) ? out : 0;
}

[[nodiscard]] int strncmp_scalar(std::uintptr_t p1, std::uintptr_t p2, std::size_t count) noexcept {
  while (count >= 8) {
    const std::size_t safe = page_safe_bytes(p1, p2);
    std::size_t chunk = count < safe ? count : safe;

    while (chunk >= 8) {
      const auto v1 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p1));
      const auto v2 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p2));
      const auto diff = v1 ^ v2;
      const auto nulls = string::has_zero_byte(v1);
      if ((diff | nulls) != 0) [[unlikely]] {
        return resolve_scalar_diff(v1, v2, diff, nulls);
      }

      p1 += 8;
      p2 += 8;
      count -= 8;
      chunk -= 8;
    }

    if (count < 8) {
      break;
    }

    const std::size_t step = page_safe_bytes(p1, p2);
    const std::size_t n = count < step ? count : step;
    int out = 0;
    if (compare_bytes(p1, p2, n, out)) {
      return out;
    }

    count -= n;
  }

  int out = 0;
  return compare_bytes(p1, p2, count, out) ? out : 0;
}

template <std::size_t W>
[[nodiscard]] int strcmp_simd(std::uintptr_t p1, std::uintptr_t p2) noexcept {
  using S = string::Simd<W>;

  while (true) {
    std::size_t safe = page_safe_bytes(p1, p2);
    while (safe >= W) {
      const auto v1 = S::load(reinterpret_cast<const void*>(p1));
      const auto v2 = S::load(reinterpret_cast<const void*>(p2));
      const auto neq = S::neq_mask(v1, v2);
      const auto nul = S::zero_mask(v1);
      if ((neq | nul) != 0) [[unlikely]] {
        return resolve_simd_diff(p1, p2, neq, nul);
      }

      p1 += W;
      p2 += W;
      safe -= W;
    }

    int out = 0;
    if (compare_bytes(p1, p2, safe, out)) {
      return out;
    }
  }
}

template <bool Bounded>
[[nodiscard]] int compare_scalar(std::uintptr_t p1, std::uintptr_t p2,
                                 std::size_t count = 0) noexcept {
  while (!Bounded || count >= 8) {
    const std::size_t safe = page_safe_bytes(p1, p2);
    std::size_t chunk = (Bounded && count < safe) ? count : safe;

    while (chunk >= 8) {
      const auto v1 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p1));
      const auto v2 = string::load<std::uint64_t>(reinterpret_cast<const void*>(p2));
      const auto diff = v1 ^ v2;
      const auto nulls = string::has_zero_byte(v1);
      if ((diff | nulls) != 0) [[unlikely]] {
        return resolve_scalar_diff(v1, v2, diff, nulls);
      }

      p1 += 8;
      p2 += 8;
      chunk -= 8;

      if constexpr (Bounded) {
        count -= 8;
      }
    }

    if constexpr (Bounded) {
      if (count < 8) {
        break;
      }
    }

    const std::size_t step = page_safe_bytes(p1, p2);
    const std::size_t n = (Bounded && count < step) ? count : step;
    int out = 0;
    if (compare_bytes(p1, p2, n, out)) {
      return out;
    }

    if constexpr (Bounded) {
      count -= n;
    }
  }

  if constexpr (Bounded) {
    int out = 0;
    return compare_bytes(p1, p2, count, out) ? out : 0;
  }

  std::unreachable();
}

template <std::size_t W, bool Bounded>
[[nodiscard]] int compare_simd(std::uintptr_t p1, std::uintptr_t p2,
                               std::size_t count = 0) noexcept {
  using S = string::Simd<W>;

  while (!Bounded || count >= W) {
    const std::size_t safe = page_safe_bytes(p1, p2);
    std::size_t chunk = (Bounded && count < safe) ? count : safe;

    while (chunk >= W) {
      const auto v1 = S::load(reinterpret_cast<const void*>(p1));
      const auto v2 = S::load(reinterpret_cast<const void*>(p2));
      const auto neq = S::neq_mask(v1, v2);
      const auto nul = S::zero_mask(v1);
      if ((neq | nul) != 0) [[unlikely]] {
        return resolve_simd_diff(p1, p2, neq, nul);
      }

      p1 += W;
      p2 += W;
      chunk -= W;
      if constexpr (Bounded) {
        count -= W;
      }
    }

    if constexpr (Bounded) {
      if (count < W) {
        break;
      }
    }

    const std::size_t step = page_safe_bytes(p1, p2);
    const std::size_t n = (Bounded && count < step) ? count : step;
    int out = 0;
    if (compare_bytes(p1, p2, n, out)) {
      return out;
    }

    if constexpr (Bounded) {
      count -= n;
    }
  }

  if constexpr (Bounded) {
    if (count == 0) {
      return 0;
    }

    if constexpr (string::isa::kCurrent.avx512) {
      const auto valid = string::low_bits(static_cast<std::uint32_t>(count));
      const auto v1 = S::load_masked(reinterpret_cast<const void*>(p1), valid);
      const auto v2 = S::load_masked(reinterpret_cast<const void*>(p2), valid);
      const auto neq = S::neq_mask(v1, v2);
      const auto nul = S::zero_mask(v1) & valid;
      return (neq | nul) == 0 ? 0 : resolve_simd_diff(p1, p2, neq, nul);
    }

    return compare_scalar<true>(p1, p2, count);
  }

  std::unreachable();
}
}  // namespace

int strncmp(const char* s1, const char* s2, std::size_t count) noexcept {
  if (count == 0 || s1 == s2) [[unlikely]] {
    return 0;
  }

  const auto p1 = reinterpret_cast<std::uintptr_t>(s1);
  const auto p2 = reinterpret_cast<std::uintptr_t>(s2);

  if constexpr (string::isa::kTuning.vec_width >= 16) {
    return compare_simd<string::isa::kTuning.vec_width, true>(p1, p2, count);
  } else {
    return compare_scalar<true>(p1, p2, count);
  }
}

int strcmp(const char* s1, const char* s2) noexcept {
  if (s1 == s2) [[unlikely]] {
    return 0;
  }

  const auto p1 = reinterpret_cast<std::uintptr_t>(s1);
  const auto p2 = reinterpret_cast<std::uintptr_t>(s2);

  if constexpr (string::isa::kTuning.vec_width >= 16) {
    return compare_simd<string::isa::kTuning.vec_width, false>(p1, p2);
  } else {
    return compare_scalar<false>(p1, p2);
  }
}
}  // namespace KLIB_NAMESPACE
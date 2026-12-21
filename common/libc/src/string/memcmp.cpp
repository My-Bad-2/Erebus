#include <macros/compiler.h>

#include <cstring>

import std;
import erebus.base;
import erebus.simd;

namespace {
namespace simd = KLIB_NAMESPACE::simd;
[[maybe_unused, nodiscard, gnu::always_inline]] int diff_at(std::uintptr_t p1, std::uintptr_t p2,
                                                            std::size_t offset) noexcept {
  auto a = *reinterpret_cast<const std::uint8_t*>(p1 + offset);
  auto b = *reinterpret_cast<const std::uint8_t*>(p2 + offset);
  return static_cast<int>(a) - static_cast<int>(b);
}

template <typename T, typename... Offsets>
[[nodiscard, gnu::always_inline]] int compare_chunks(std::uintptr_t p1, std::uintptr_t p2,
                                                     Offsets... offsets) noexcept {
  int diff;
  (void)(((diff = simd::check_chunk<T>(p1, p2, static_cast<std::size_t>(offsets))) != 0) || ...);
  return diff;
}

template <std::size_t W>
[[nodiscard, gnu::always_inline]] int cmp_vec(std::uintptr_t p1, std::uintptr_t p2,
                                              std::size_t offset) noexcept {
  using S = simd::Simd<W>;
  auto neq = S::neq_mask(S::load(reinterpret_cast<const void*>(p1 + offset)),
                         S::load(reinterpret_cast<const void*>(p2 + offset)));
  return neq == 0 ? 0 : diff_at(p1, p2, offset + simd::first_set_bit(neq));
}

template <std::size_t W>
[[nodiscard]] int memcmp_simd(std::uintptr_t p1, std::uintptr_t p2, std::size_t count) noexcept {
  using S = simd::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  if (count <= W) {
    if constexpr (simd::isa::kCurrent.avx512) {
      auto valid = simd::low_bits(static_cast<std::uint32_t>(count));
      auto neq = S::neq_mask(S::load_masked(reinterpret_cast<const void*>(p1), valid),
                             S::load_masked(reinterpret_cast<const void*>(p2), valid));
      return neq == 0 ? 0 : diff_at(p1, p2, simd::first_set_bit(neq));
    } else if constexpr (W > 16) {
      if (int d = cmp_vec<W / 2>(p1, p2, 0)) {
        return d;
      }

      return cmp_vec<W / 2>(p1, p2, count - (W / 2));
    }
  }

  if (count <= 2 * W) {
    if (int d = cmp_vec<W>(p1, p2, 0)) {
      return d;
    }

    return cmp_vec<W>(p1, p2, count - W);
  }

  // Main loop
  std::size_t offset = 0;
  for (; count - offset >= kStride; offset += kStride) {
    std::array neqs = {
        S::neq_mask(S::load(reinterpret_cast<const void*>(p1 + offset + 0 * W)),
                    S::load(reinterpret_cast<const void*>(p2 + offset + 0 * W))),
        S::neq_mask(S::load(reinterpret_cast<const void*>(p1 + offset + 1 * W)),
                    S::load(reinterpret_cast<const void*>(p2 + offset + 1 * W))),
        S::neq_mask(S::load(reinterpret_cast<const void*>(p1 + offset + 2 * W)),
                    S::load(reinterpret_cast<const void*>(p2 + offset + 2 * W))),
        S::neq_mask(S::load(reinterpret_cast<const void*>(p1 + offset + 3 * W)),
                    S::load(reinterpret_cast<const void*>(p2 + offset + 3 * W))),
    };

    if (((neqs[0] | neqs[1]) | (neqs[2] | neqs[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (neqs[i] != 0) {
          return diff_at(p1, p2, offset + i * W + simd::first_set_bit(neqs[i]));
        }
      }
    }
  }

  for (; count - offset >= W; offset += W) {
    if (int d = cmp_vec<W>(p1, p2, offset)) [[unlikely]] {
      return d;
    }
  }

  return offset < count ? cmp_vec<W>(p1, p2, count - W) : 0;
}

[[nodiscard, gnu::always_inline]] int cmp32_scalar(std::uintptr_t p1, std::uintptr_t p2,
                                                   std::size_t offset) noexcept {
  std::array a = {
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p1 + offset + 0)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p1 + offset + 8)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p1 + offset + 16)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p1 + offset + 24)),
  };
  std::array b = {
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p2 + offset + 0)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p2 + offset + 8)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p2 + offset + 16)),
      simd::load<std::uint64_t>(reinterpret_cast<const void*>(p2 + offset + 24)),
  };

  if ((((a[0] ^ b[0]) | (a[1] ^ b[1])) | ((a[2] ^ b[2]) | (a[3] ^ b[3]))) == 0) [[likely]] {
    return 0;
  }

  for (std::size_t i = 0; i < 4; ++i) {
    if (a[i] != b[i]) {
      return simd::diff_bytes(a[i], b[i]);
    }
  }

  return 0;
}

[[maybe_unused, nodiscard]] int memcmp_scalar(std::uintptr_t p1, std::uintptr_t p2,
                                              std::size_t count) noexcept {
  if (count <= 32) {
    return compare_chunks<std::uint64_t>(p1, p2, 0, 8, count - 16, count - 8);
  }

  std::size_t offset = 0;
  for (; count - offset >= 32; offset += 32) {
    if (int d = cmp32_scalar(p1, p2, offset)) [[unlikely]] {
      return d;
    }
  }

  return offset < count ? cmp32_scalar(p1, p2, count - 32) : 0;
}
}  // namespace

extern "C" {
int memcmp(const void* s1, const void* s2, std::size_t count) noexcept {
  if (count == 0 || s1 == s2) [[unlikely]] {
    return 0;
  }

  auto p1 = reinterpret_cast<std::uintptr_t>(s1);
  auto p2 = reinterpret_cast<std::uintptr_t>(s2);

  if (count <= 16) [[likely]] {
    if (count >= 8) return compare_chunks<std::uint64_t>(p1, p2, 0, count - 8);
    if (count >= 4) return compare_chunks<std::uint32_t>(p1, p2, 0, count - 4);
    if (count >= 2) return compare_chunks<std::uint16_t>(p1, p2, 0, count - 2);
    return compare_chunks<std::uint8_t>(p1, p2, 0);
  }

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    return memcmp_simd<simd::isa::kTuning.vec_width>(p1, p2, count);
  } else {
    return memcmp_scalar(p1, p2, count);
  }
}
}  // extern "C"

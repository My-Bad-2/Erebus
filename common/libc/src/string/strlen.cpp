#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "simd/simd.hpp"

namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace maths = KLIB_NAMESPACE::maths;
template <std::size_t W, bool Bounded>
[[nodiscard]] std::size_t scan_nul_simd(const char* str, std::size_t maxlen = 0) noexcept {
  using S = simd::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  const auto clamp = [maxlen](std::size_t len) noexcept {
    if constexpr (Bounded) {
      return len < maxlen ? len : maxlen;
    } else {
      return len;
    }
  };

  if constexpr (Bounded && simd::isa::kCurrent.avx512) {
    if (maxlen <= W) {
      const auto valid = simd::low_bits(static_cast<std::uint32_t>(maxlen));
      const auto hit = S::zero_mask(S::load_masked(str, valid)) & valid;
      return hit != 0 ? simd::first_set_bit(hit) : maxlen;
    }
  }

  const auto base = reinterpret_cast<std::uintptr_t>(str);
  const auto misalign = static_cast<std::uint32_t>(base & (W - 1));
  auto cur = maths::align_down(base, W);

  if (auto mask = S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur))) >> misalign) {
    return clamp(simd::first_set_bit(mask));
  }

  std::size_t scanned = W - misalign;
  cur += W;

  // Align to `kStride`.
  while ((!Bounded || scanned < maxlen) && (cur & (kStride - 1)) != 0) {
    if (const auto mask = S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur)))) {
      return clamp(scanned + simd::first_set_bit(mask));
    }

    cur += W;
    scanned += W;
  }

  for (; !Bounded || (scanned < maxlen && maxlen - scanned >= kStride);
       cur += kStride, scanned += kStride) {
    const std::array masks = {
        S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur + 0 * W))),
        S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur + 1 * W))),
        S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur + 2 * W))),
        S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur + 3 * W))),
    };

    if (((masks[0] | masks[1]) | (masks[2] | masks[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (masks[i] != 0) {
          return scanned + i * W + simd::first_set_bit(masks[i]);
        }
      }
    }
  }

  if constexpr (Bounded) {
    for (; scanned < maxlen; cur += W, scanned += W) {
      if (const auto mask = S::zero_mask(S::load_aligned(reinterpret_cast<const void*>(cur)))) {
        return clamp(scanned + simd::first_set_bit(mask));
      }
    }

    return maxlen;
  }

  std::unreachable();
}

template <bool Bounded>
[[nodiscard]] std::size_t scan_nul_scalar(const char* str, std::size_t maxlen = 0) noexcept {
  using simd::has_zero_byte;

  const auto clamp = [maxlen](std::size_t len) noexcept {
    if constexpr (Bounded) {
      return len < maxlen ? len : maxlen;
    } else {
      return len;
    }
  };

  const auto base = reinterpret_cast<std::uintptr_t>(str);
  const auto offset = simd::word_offset(str);
  const auto first = simd::load_aligned<std::uint64_t>(str) | simd::low_bytes(offset);
  if (const auto match = has_zero_byte(first)) {
    return clamp((simd::first_set_bit(match) / 8) - offset);
  }

  auto cur = maths::align_down(base, 8u) + 8;
  std::size_t scanned = 8 - offset;

  while ((!Bounded || scanned < maxlen) && (cur & 31u) != 0) {
    const auto w = simd::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(cur));
    if (const auto match = has_zero_byte(w)) {
      return clamp(scanned + (simd::first_set_bit(match) / 8));
    }

    cur += 8;
    scanned += 8;
  }

  for (; !Bounded || (scanned < maxlen && maxlen - scanned >= 32); cur += 32, scanned += 32) {
    const auto* w = reinterpret_cast<const std::uint64_t*>(cur);
    const std::array masks = {
        has_zero_byte(w[0]),
        has_zero_byte(w[1]),
        has_zero_byte(w[2]),
        has_zero_byte(w[3]),
    };

    if (((masks[0] | masks[1]) | (masks[2] | masks[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (masks[i] != 0) {
          return scanned + i * 8 + (simd::first_set_bit(masks[i]) / 8);
        }
      }
    }
  }

  if constexpr (Bounded) {
    for (; scanned < maxlen; cur += 8, scanned += 8) {
      const auto w = simd::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(cur));
      if (const auto match = has_zero_byte(w)) [[unlikely]] {
        return clamp(scanned + (simd::first_set_bit(match) / 8));
      }
    }

    return maxlen;
  }

  std::unreachable();
}
}  // namespace

extern "C" {
std::size_t strlen(const char* str) noexcept {
  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    return scan_nul_simd<simd::isa::kTuning.vec_width, false>(str);
  } else {
    return scan_nul_scalar<false>(str);
  }
}

std::size_t strnlen(const char* str, std::size_t maxlen) noexcept {
  if (maxlen == 0) [[unlikely]] {
    return 0;
  }

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    return scan_nul_simd<simd::isa::kTuning.vec_width, true>(str, maxlen);
  } else {
    return scan_nul_scalar<true>(str, maxlen);
  }
}
}  // extern "C"

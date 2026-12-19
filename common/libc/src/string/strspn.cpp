#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "simd/simd.hpp"

namespace {
namespace simd = KLIB_NAMESPACE::simd;

class ByteSet {
  std::array<std::uint64_t, 4> m_bits{};

 public:
  constexpr void add(unsigned char c) noexcept { m_bits[c >> 6] |= std::uint64_t{1} << (c & 63); }

  [[nodiscard]] constexpr bool contains(unsigned char c) const noexcept {
    return ((m_bits[c >> 6] >> (c & 63)) & 1u) != 0;
  }
};

template <std::size_t W, bool Accept>
[[nodiscard]] std::size_t span_small_simd(const char* str, const char* chars,
                                          std::size_t set_len) noexcept {
  using S = simd::Simd<W>;
  using Mask = typename S::Mask;
  constexpr Mask kFullMask = W == 16 ? Mask{0xFFFFu} : ~Mask{0};

  const auto b0 = static_cast<std::uint8_t>(chars[0]);
  const auto d0 = S::broadcast(b0);
  const auto d1 = S::broadcast(set_len > 1 ? static_cast<std::uint8_t>(chars[1]) : b0);
  const auto d2 = S::broadcast(set_len > 2 ? static_cast<std::uint8_t>(chars[2]) : b0);
  const auto d3 = S::broadcast(set_len > 3 ? static_cast<std::uint8_t>(chars[3]) : b0);

  const auto stop_mask = [&](typename S::Vec v) noexcept -> Mask {
    if constexpr (Accept) {
      if (set_len == 1) {
        return S::neq_mask(v, d0);
      }

      const Mask matched =
          (S::eq_mask(v, d0) | S::eq_mask(v, d1)) | (S::eq_mask(v, d2) | S::eq_mask(v, d3));
      return ~matched & kFullMask;
    } else {
      if (set_len == 1) {
        return S::zero_mask(v) | S::eq_mask(v, d0);
      }

      return S::zero_mask(v) | (S::eq_mask(v, d0) | S::eq_mask(v, d1)) |
             (S::eq_mask(v, d2) | S::eq_mask(v, d3));
    }
  };

  const auto base = reinterpret_cast<std::uintptr_t>(str);
  const auto misalign = static_cast<std::uint32_t>(base & (W - 1));
  auto addr = base & ~(W - 1);

  if (const Mask m = stop_mask(S::load_aligned(reinterpret_cast<const void*>(addr))) >> misalign) {
    return simd::first_set_bit(m);
  }

  std::size_t len = W - misalign;
  addr += W;

  for (;; addr += W, len += W) {
    if (const Mask m = stop_mask(S::load_aligned(reinterpret_cast<const void*>(addr)))) {
      return len + simd::first_set_bit(m);
    }
  }
}

template <bool Accept, std::size_t W = 16>
[[nodiscard]] std::size_t span_pcmpistri(const char* str, const char* chars,
                                         std::size_t set_len) noexcept {
  using S16 = simd::Simd<W>;
  constexpr int kMode = Accept ? 0x10 : 0x00;

  alignas(16) std::array<char, 16> set_buf{};
  for (std::size_t i = 0; i < set_len; ++i) {
    set_buf[i] = chars[i];
  }

  const auto set_vec = S16::load_aligned(set_buf.data());

  ByteSet fallback{};
  auto p = reinterpret_cast<std::uintptr_t>(str);
  std::size_t len = 0;
  bool fallback_ready = false;

  while (true) {
    std::size_t safe = 4096 - (p & 4095);
    while (safe >= 16) {
      const auto v = S16::load(reinterpret_cast<const void*>(p));
      const int idx = S16::template pcmpistri<kMode>(set_vec, v);
      if (idx < 16) {
        return len + static_cast<std::size_t>(idx);
      }

      if constexpr (!Accept) {
        if (const auto nul = S16::zero_mask(v)) {
          return len + simd::first_set_bit(nul);
        }
      }

      p += 16;
      len += 16;
      safe -= 16;
    }

    if (!fallback_ready) {
      for (std::size_t i = 0; i < set_len; ++i) {
        fallback.add(static_cast<unsigned char>(chars[i]));
      }

      if constexpr (!Accept) {
        fallback.add(0);
      }

      fallback_ready = true;
    }

    for (; safe > 0; --safe, ++p, ++len) {
      if (fallback.contains(*reinterpret_cast<const unsigned char*>(p)) != Accept) {
        return len;
      }
    }
  }
}

template <bool Accept>
[[nodiscard]] std::size_t span(const char* str, const char* chars) noexcept {
  if (chars[0] == '\0') [[unlikely]] {
    return Accept ? 0 : strlen(str);
  }

  std::size_t set_len = 0;
  while (set_len <= 16 && chars[set_len] != '\0') {
    ++set_len;
  }

  if constexpr (simd::isa::kTuning.vec_width >= 16) {
    if (set_len <= 4) {
      return span_small_simd<simd::isa::kTuning.vec_width, Accept>(str, chars, set_len);
    }

    if constexpr (simd::isa::kCurrent.sse42) {
      if (set_len <= 16) {
        return span_pcmpistri<Accept>(str, chars, set_len);
      }
    }
  }

  ByteSet set;
  for (const auto* c = reinterpret_cast<const std::uint8_t*>(chars); *c != 0; ++c) {
    set.add(*c);
  }

  if constexpr (!Accept) {
    set.add(0);
  }

  const auto* s = reinterpret_cast<const std::uint8_t*>(str);
  std::size_t len = 0;
  while (set.contains(s[len]) == Accept) {
    ++len;
  }

  return len;
}
}  // namespace

extern "C" {
std::size_t strspn(const char* str, const char* accept) noexcept { return span<true>(str, accept); }
std::size_t strcspn(const char* str, const char* reject) noexcept {
  return span<false>(str, reject);
}
}  // extern "C"

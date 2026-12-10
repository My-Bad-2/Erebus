#include "../include/string.hpp"
#include "string.h"

namespace KLIB_NAMESPACE {
namespace {
template <std::size_t W>
[[nodiscard]] void* memchr_simd(const void* ptr, std::uint8_t byte, std::size_t count) noexcept {
  using S = string::Simd<W>;
  constexpr std::size_t kStride = 4 * W;

  const auto pattern = S::broadcast(byte);
  const auto base = reinterpret_cast<std::uintptr_t>(ptr);

  if constexpr (string::isa::kCurrent.avx512) {
    if (count <= W) {
      const auto valid = string::low_bits(static_cast<std::uint32_t>(count));
      const auto hit = S::eq_mask(S::load_masked(ptr, valid), pattern) & valid;
      return hit != 0 ? reinterpret_cast<void*>(base + string::first_set_bit(hit)) : nullptr;
    }
  }

  const auto misalign = static_cast<std::uint32_t>(base & (W - 1));
  auto addr = maths::align_down(base, W);

  if (auto mask =
          S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr)), pattern) >> misalign) {
    const std::size_t pos = string::first_set_bit(mask);
    return pos < count ? reinterpret_cast<void*>(base + pos) : nullptr;
  }

  const std::size_t head = W - misalign;
  if (count <= head) {
    return nullptr;
  }

  std::size_t remaining = count - head;
  addr += W;

  // Align to a 64-byte cache line
  if constexpr (W < 64) {
    while ((addr & 63) != 0) {
      if (auto mask = S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr)), pattern)) {
        const std::size_t idx = string::first_set_bit(mask);
        return idx < remaining ? reinterpret_cast<void*>(addr + idx) : nullptr;
      }

      if (remaining <= W) {
        return nullptr;
      }

      addr += W;
      remaining -= W;
    }
  }

  for (; remaining >= kStride; addr += kStride, remaining -= kStride) {
    const std::array masks = {
        S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr + 0 * W)), pattern),
        S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr + 1 * W)), pattern),
        S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr + 2 * W)), pattern),
        S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr + 3 * W)), pattern),
    };

    if (((masks[0] | masks[1]) | (masks[2] | masks[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (masks[i] != 0) {
          return reinterpret_cast<void*>(addr + i * W + string::first_set_bit(masks[i]));
        }
      }
    }
  }

  // Aligned tail.
  while (remaining > 0) {
    if (auto mask = S::eq_mask(S::load_aligned(reinterpret_cast<const void*>(addr)), pattern)) {
      const std::size_t idx = string::first_set_bit(mask);
      return idx < remaining ? reinterpret_cast<void*>(addr + idx) : nullptr;
    }

    if (remaining <= W) {
      break;
    }

    addr += W;
    remaining -= W;
  }

  return nullptr;
}

[[nodiscard]] void* memchr_scalar(const void* ptr, std::uint8_t byte, std::size_t count) noexcept {
  using string::has_zero_byte;

  const auto pattern = string::broadcast_byte(byte);
  const auto base = reinterpret_cast<std::uintptr_t>(ptr);
  const auto offset = string::word_offset(ptr);
  auto word = maths::align_down(base, 8u);

  const auto first = string::load_aligned<std::uint64_t>(ptr);
  if (const auto match = has_zero_byte((first ^ pattern) | string::low_bytes(offset))) {
    const std::size_t pos = (string::first_set_bit(match) / 8) - offset;
    return pos < count ? reinterpret_cast<void*>(base + pos) : nullptr;
  }

  const std::size_t head = 8 - offset;
  if (count <= head) {
    return nullptr;
  }

  std::size_t remaining = count - head;
  word += 8;

  while ((word & 31) != 0) {
    const auto w = string::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(word));
    if (const auto match = has_zero_byte(w ^ pattern)) {
      const std::size_t idx = string::first_set_bit(match) / 8;
      return idx < remaining ? reinterpret_cast<void*>(word + idx) : nullptr;
    }

    if (remaining <= 8) {
      return nullptr;
    }

    word += 8;
    remaining -= 8;
  }

  for (; remaining >= 32; word += 32, remaining -= 32) {
    const auto* w = reinterpret_cast<const std::uint64_t*>(word);
    const std::array masks = {
        has_zero_byte(w[0] ^ pattern),
        has_zero_byte(w[1] ^ pattern),
        has_zero_byte(w[2] ^ pattern),
        has_zero_byte(w[3] ^ pattern),
    };

    if (((masks[0] | masks[1]) | (masks[2] | masks[3])) != 0) [[unlikely]] {
      for (std::size_t i = 0; i < 4; ++i) {
        if (masks[i] != 0) {
          return reinterpret_cast<void*>(word + i * 8 + (string::first_set_bit(masks[i]) / 8));
        }
      }
    }
  }

  while (remaining > 0) {
    const auto w = string::load_aligned<std::uint64_t>(reinterpret_cast<const void*>(word));
    if (const auto match = has_zero_byte(w ^ pattern)) [[unlikely]] {
      const std::size_t idx = string::first_set_bit(match) / 8;
      return idx < remaining ? reinterpret_cast<void*>(word + idx) : nullptr;
    }

    if (remaining <= 8) {
      break;
    }

    word += 8;
    remaining -= 8;
  }

  return nullptr;
}
}  // namespace

void* memchr(const void* ptr, int ch, std::size_t count) noexcept {
  if (count == 0) [[unlikely]] {
    return nullptr;
  }

  const auto byte = static_cast<std::uint8_t>(ch);
  if constexpr (string::isa::kTuning.vec_width >= 16) {
    return memchr_simd<string::isa::kTuning.vec_width>(ptr, byte, count);
  } else {
    return memchr_scalar(ptr, byte, count);
  }
}
}  // namespace KLIB_NAMESPACE

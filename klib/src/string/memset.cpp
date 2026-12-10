#include "../include/string.hpp"
#include "string.h"

namespace KLIB_NAMESPACE {
namespace {
template <std::size_t W, bool NonTemporal>
[[gnu::always_inline]] void fill_large_simd(std::uintptr_t d, typename string::Simd<W>::Vec v,
                                            std::size_t count) noexcept {
  using S = string::Simd<W>;
  constexpr std::size_t kStride = 4 * W;
  const std::uintptr_t d_end = d + count;

  // Store unaligned head, then advance `d` to a W-byte boundary.
  S::store_at(d, 0, v);
  const std::size_t step = W - (d & (W - 1));
  d += step;
  std::size_t rem = count - step;

  auto store_vec = [](void* dst, typename S::Vec val) noexcept {
    if constexpr (NonTemporal) {
      S::stream_store(dst, val);
    } else {
      S::store_aligned(dst, val);
    }
  };

  for (; rem >= kStride; d += kStride, rem -= kStride) {
    store_vec(reinterpret_cast<void*>(d + 0 * W), v);
    store_vec(reinterpret_cast<void*>(d + 1 * W), v);
    store_vec(reinterpret_cast<void*>(d + 2 * W), v);
    store_vec(reinterpret_cast<void*>(d + 3 * W), v);
  }

  for (; rem >= W; d += W, rem -= W) {
    store_vec(reinterpret_cast<void*>(d), v);
  }

  if constexpr (NonTemporal) {
    string::sfence();
  }

  if (rem > 0) {
    S::store_at(d_end - W, 0, v);
  }
}

template <std::size_t W>
[[gnu::always_inline]] void memset_simd(std::uintptr_t d, std::uint8_t byte,
                                        std::size_t count) noexcept {
  using S = string::Simd<W>;
  const auto v = S::broadcast(byte);

  if (count <= W) {
    if constexpr (string::isa::kCurrent.avx512) {
      S::store_masked_at(d, 0, v, string::low_bits(static_cast<std::uint32_t>(count)));
    } else if constexpr (W > 16) {
      const auto v_half = string::Simd<W / 2>::broadcast(byte);
      string::Simd<W / 2>::store_at(d, 0, v_half);
      string::Simd<W / 2>::store_at(d, count - (W / 2), v_half);
    }

    return;
  }

  if (count <= 2 * W) {
    S::store_at(d, 0, v);
    S::store_at(d, count - W, v);
    return;
  }

  if (count <= 4 * W) {
    S::store_at(d, 0, v);
    S::store_at(d, W, v);
    S::store_at(d, count - 2 * W, v);
    S::store_at(d, count - W, v);
    return;
  }

  if (count < string::isa::kTuning.nt_threshold) [[likely]] {
    fill_large_simd<W, false>(d, v, count);
  } else {
    fill_large_simd<W, true>(d, v, count);
  }
}

[[gnu::always_inline]] void memset_scalar(void* dest, std::uintptr_t d, std::uint8_t byte,
                                          std::size_t count) noexcept {
  const auto v = string::broadcast_byte(byte);
  const auto store64 = [v](std::uintptr_t at) noexcept {
    string::store<std::uint64_t>(reinterpret_cast<void*>(at), v);
  };

  if (count <= 32) {
    store64(d);
    store64(d + 8);
    store64(d + count - 16);
    store64(d + count - 8);
    return;
  }

  if (count <= 64) {
    store64(d);
    store64(d + 8);
    store64(d + 16);
    store64(d + 24);
    store64(d + count - 32);
    store64(d + count - 24);
    store64(d + count - 16);
    store64(d + count - 8);
    return;
  }

  if (count <= 256) {
    const std::uintptr_t d_end = d + count;
    for (std::size_t rem = count; rem > 32; d += 32, rem -= 32) {
      store64(d);
      store64(d + 8);
      store64(d + 16);
      store64(d + 24);
    }

    store64(d_end - 32);
    store64(d_end - 24);
    store64(d_end - 16);
    store64(d_end - 8);
    return;
  }

  string::rep_stosb(dest, byte, count);
}
}  // namespace

void* memset(void* dest, int ch, std::size_t count) noexcept {
  if (count == 0) [[unlikely]] {
    return dest;
  }

  const auto byte = static_cast<std::uint8_t>(ch);
  const auto d = reinterpret_cast<std::uintptr_t>(dest);

  if (count <= 16) [[likely]] {
    if (count >= 8) {
      const auto v64 = string::broadcast_byte(byte);
      string::store<std::uint64_t>(reinterpret_cast<void*>(d), v64);
      string::store<std::uint64_t>(reinterpret_cast<void*>(d + count - 8), v64);
    } else if (count >= 4) {
      const std::uint32_t v32 = std::uint32_t{byte} * 0x0101'0101;
      string::store<std::uint32_t>(reinterpret_cast<void*>(d), v32);
      string::store<std::uint32_t>(reinterpret_cast<void*>(d + count - 4), v32);
    } else if (count >= 2) {
      const auto v16 = static_cast<std::uint16_t>(std::uint16_t{byte} * 0x0101);
      string::store<std::uint16_t>(reinterpret_cast<void*>(d), v16);
      string::store<std::uint16_t>(reinterpret_cast<void*>(d + count - 2), v16);
    } else {
      string::store<std::uint8_t>(reinterpret_cast<void*>(d), byte);
    }

    return dest;
  }

  if constexpr (string::isa::kTuning.vec_width >= 16) {
    memset_simd<string::isa::kTuning.vec_width>(d, byte, count);
  } else {
    memset_scalar(dest, d, byte, count);
  }

  return dest;
}
}  // namespace KLIB_NAMESPACE
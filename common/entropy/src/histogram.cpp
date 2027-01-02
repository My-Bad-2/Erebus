module;

#include <macros/compiler.h>

module erebus.entropy;

import std;
import :histogram;
import :internal_simd;

namespace KLIB_NAMESPACE::entropy::histogram {
HistogramStats count_bytes(std::span<const std::byte> data) noexcept {
  HistogramStats stats{};
  detail::simd_ops::histogram_bytes(data.data(), data.size(), stats);
  return stats;
}

bool is_uniform_bytes(std::span<const std::byte> data) noexcept {
  return detail::simd_ops::is_uniform_bytes(data.data(), data.size());
}
}  // namespace KLIB_NAMESPACE::entropy::histogram

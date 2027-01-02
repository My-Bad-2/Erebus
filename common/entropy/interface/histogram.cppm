module;

#include <macros/compiler.h>

export module erebus.entropy:histogram;

import std;

export namespace KLIB_NAMESPACE::entropy::histogram {
struct HistogramStats {
  std::array<std::uint32_t, 256> counts{};
  std::size_t total = 0;
  std::uint16_t unique_symbols = 0;
  std::uint8_t max_symbol = 0;
  std::uint32_t max_count = 0;
  bool is_uniform = false;
};

[[nodiscard]] HistogramStats count_bytes(std::span<const std::byte> data) noexcept;

[[nodiscard]] bool is_uniform_bytes(std::span<const std::byte> data) noexcept;
}  // namespace KLIB_NAMESPACE::entropy::histogram

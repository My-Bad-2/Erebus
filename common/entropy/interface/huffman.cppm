module;

#include <macros/compiler.h>

export module erebus.entropy:huffman;

import std;

export namespace KLIB_NAMESPACE::entropy::huffman {
inline constexpr std::uint8_t MAX_BITS = 11;
inline constexpr std::uint8_t WEIGHT_FSE_MAX_LOG = 6;
inline constexpr std::uint8_t MAX_WEIGHT_SYM = 12;

struct DecodeEntry {
  std::uint8_t symbol = 0;
  std::uint8_t num_bits = 0;
};
static_assert(sizeof(DecodeEntry) == 2);

struct DecodeTable {
  static constexpr std::size_t MAX_SIZE = std::size_t{1} << MAX_BITS;

  std::array<DecodeEntry, MAX_SIZE> entries{};
  std::uint8_t max_bits = 0;
  bool valid = false;

  [[nodiscard]] bool build_from_weights(std::span<const std::uint8_t> weights) noexcept;

  [[nodiscard]] std::optional<std::size_t> read_header(std::span<const std::byte> src) noexcept;

  [[nodiscard]] bool decode_1x(std::span<const std::byte> src,
                               std::span<std::byte> dst) const noexcept;

  // Expects 6-byte LE16 jump table followed by the 4 backward Huffman streams.
  [[nodiscard]] bool decode_4x(std::span<const std::byte> streams_with_jump_table,
                               std::span<std::byte> dst) const noexcept;
};

struct EncodeTable {
  std::array<std::uint16_t, 256> code{};
  std::array<std::uint8_t, 256> bits{};
  std::array<std::uint8_t, 256> weight{};
  std::uint8_t max_bits = 0;
  std::uint8_t max_sym = 0;
  bool valid = false;

  // Supports full 0..255 byte alphabets via two-queue tree build + Kraft depth limiting.
  [[nodiscard]] bool build_from_counts(std::span<const std::uint32_t, 256> counts,
                                       std::uint8_t max_bits_limit = MAX_BITS) noexcept;

  [[nodiscard]] bool build_from_data(std::span<const std::byte> data,
                                     std::uint8_t max_bits_limit = MAX_BITS) noexcept;

  // Picks the smaller of direct 4-bit weights (max_sym <= 127) and FSE-compressed weights.
  [[nodiscard]] std::optional<std::size_t> write_header(std::span<std::byte> dst) const noexcept;

  [[nodiscard]] std::optional<std::size_t> encode_1x(std::span<const std::byte> src,
                                                     std::span<std::byte> dst) const noexcept;

  // Writes 6-byte LE16 jump table followed by the 4 backward Huffman streams.
  [[nodiscard]] std::optional<std::size_t> encode_4x(std::span<const std::byte> src,
                                                     std::span<std::byte> dst) const noexcept;
};
}  // namespace KLIB_NAMESPACE::entropy::huffman

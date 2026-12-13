#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector.hpp>

namespace user::blk_mgr {
struct PartitionDesc {
  std::uint32_t index{0};
  bool is_gpt{false};
  std::uint64_t start_lba{0};
  std::uint64_t block_count{0};
};

// Pure CRC32 (IEEE 802.3) used for GPT header and entry array validation.
[[nodiscard]] std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept;

// Parses GPT (preferred) or legacy MBR from raw disk prefix bytes starting at LBA 0.
[[nodiscard]] ulib::Vector<PartitionDesc> parse_partitions(std::span<const std::byte> prefix_bytes,
                                                           std::uint32_t block_size,
                                                           std::uint64_t total_blocks) noexcept;
}  // namespace user::blk_mgr
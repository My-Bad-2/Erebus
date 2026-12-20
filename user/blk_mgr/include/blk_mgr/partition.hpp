#pragma once

#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace user::blk_mgr {
struct GptHeaderInfo {
  std::uint64_t partition_entry_lba{0};
  std::uint32_t num_partition_entries{0};
  std::uint32_t size_of_partition_entry{0};
  std::uint64_t entry_array_bytes{0};
  std::uint64_t entry_array_sectors{0};
};

struct PartitionDesc {
  std::uint32_t index{0};
  bool is_gpt{false};
  std::uint8_t mbr_type{0};
  std::uint64_t start_lba{0};
  std::uint64_t block_count{0};
  std::array<std::uint8_t, 16> type_guid{};
  std::array<std::uint8_t, 16> unique_guid{};
};

// Pure CRC32 (IEEE 802.3) used for GPT header and entry array validation.
[[nodiscard]] std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept;

// Returns true if LBA 0 holds a valid MBR signature with a protective GPT (0xEE) entry.
[[nodiscard]] bool has_protective_mbr(std::span<const std::byte> prefix_bytes,
                                      std::uint32_t block_size) noexcept;

// Validates a single GPT header sector and returns checked entry-array geometry.
[[nodiscard]] std::optional<GptHeaderInfo> inspect_gpt_header(std::span<const std::byte> hdr_sector,
                                                              std::uint64_t expected_hdr_lba,
                                                              std::uint32_t block_size,
                                                              std::uint64_t total_blocks) noexcept;

// Validates a GPT header sector and entry array bytes, appending all valid non-zero entries.
[[nodiscard]] bool parse_gpt_entries(std::span<const std::byte> hdr_sector,
                                     std::uint64_t expected_hdr_lba,
                                     std::span<const std::byte> entry_bytes,
                                     std::uint32_t block_size, std::uint64_t total_blocks,
                                     ulib::Vector<PartitionDesc>& out) noexcept;

// Parses GPT (preferred) or legacy MBR from raw disk prefix bytes starting at LBA 0.
[[nodiscard]] ulib::Vector<PartitionDesc> parse_partitions(std::span<const std::byte> prefix_bytes,
                                                           std::uint32_t block_size,
                                                           std::uint64_t total_blocks) noexcept;

// Parses the backup GPT at the tail of the disk (ending at total_blocks - 1).
[[nodiscard]] ulib::Vector<PartitionDesc> parse_backup_gpt(std::span<const std::byte> suffix_bytes,
                                                           std::uint64_t suffix_start_lba,
                                                           std::uint32_t block_size,
                                                           std::uint64_t total_blocks) noexcept;
}  // namespace user::blk_mgr

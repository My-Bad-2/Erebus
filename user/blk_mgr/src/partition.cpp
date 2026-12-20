#include "blk_mgr/partition.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <math/maths.hpp>
#include <optional>

namespace user::blk_mgr {
namespace {
struct [[gnu::packed]] MbrEntry {
  std::uint8_t status;
  std::uint8_t chs_first[3];
  std::uint8_t type;
  std::uint8_t chs_last[3];
  std::uint32_t lba_start;
  std::uint32_t lba_count;
};
static_assert(sizeof(MbrEntry) == 16);

struct [[gnu::packed]] GptHeader {
  std::uint64_t signature;
  std::uint32_t revision;
  std::uint32_t header_size;
  std::uint32_t header_crc32;
  std::uint32_t reserved;
  std::uint64_t my_lba;
  std::uint64_t alternate_lba;
  std::uint64_t first_usable_lba;
  std::uint64_t last_usable_lba;
  std::uint8_t disk_guid[16];
  std::uint64_t partition_entry_lba;
  std::uint32_t num_partition_entries;
  std::uint32_t size_of_partition_entry;
  std::uint32_t partition_entry_array_crc32;
};
static_assert(sizeof(GptHeader) == 92);

struct [[gnu::packed]] GptEntry {
  std::uint8_t type_guid[16];
  std::uint8_t unique_guid[16];
  std::uint64_t first_lba;
  std::uint64_t last_lba;
  std::uint64_t attributes;
  std::uint16_t name[36];
};
static_assert(sizeof(GptEntry) == 128);

constexpr std::uint64_t GPT_SIGNATURE = 0x5452415020494645;  // "EFI PART"

consteval std::array<std::uint32_t, 256> make_crc32_table() noexcept {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0xEDB88320 : (crc >> 1);
    }

    table[i] = crc;
  }

  return table;
}

constexpr std::array<std::uint32_t, 256> CRC32_TABLE = make_crc32_table();

[[nodiscard]] std::uint32_t crc32_ieee_update(std::uint32_t crc,
                                              std::span<const std::byte> data) noexcept {
  for (std::byte raw : data) {
    const std::uint8_t idx = static_cast<std::uint8_t>(crc) ^ std::to_integer<std::uint8_t>(raw);
    crc = (crc >> 8) ^ CRC32_TABLE[idx];
  }

  return crc;
}

[[nodiscard]] std::uint32_t gpt_header_crc32(std::span<const std::byte> hdr_bytes) noexcept {
  constexpr std::size_t CRC_OFF = offsetof(GptHeader, header_crc32);
  constexpr std::array<std::byte, 4> ZEROS{};

  std::uint32_t crc = 0xFFFFFFFF;
  crc = crc32_ieee_update(crc, hdr_bytes.subspan(0, CRC_OFF));
  crc = crc32_ieee_update(crc, ZEROS);
  crc = crc32_ieee_update(crc, hdr_bytes.subspan(CRC_OFF + 4));
  return ~crc;
}

[[nodiscard]] bool is_zero_guid(const std::uint8_t (&guid)[16]) noexcept {
  for (const std::uint8_t b : guid) {
    if (b != 0) {
      return false;
    }
  }

  return true;
}

[[nodiscard]] bool parse_gpt_at(std::span<const std::byte> buf, std::uint64_t buf_start_lba,
                                std::uint64_t expected_hdr_lba, std::uint32_t block_size,
                                std::uint64_t total_blocks,
                                ulib::Vector<PartitionDesc>& out) noexcept {
  if (expected_hdr_lba < buf_start_lba) {
    return false;
  }

  const auto hdr_off =
      ulib::maths::checked_mul<std::uint64_t>(expected_hdr_lba - buf_start_lba, block_size);
  if (!hdr_off || *hdr_off > buf.size() || buf.size() - *hdr_off < block_size) {
    return false;
  }

  const auto hdr_sector = buf.subspan(static_cast<std::size_t>(*hdr_off), block_size);
  const auto info = inspect_gpt_header(hdr_sector, expected_hdr_lba, block_size, total_blocks);
  if (!info || info->partition_entry_lba < buf_start_lba) {
    return false;
  }

  const auto entry_off = ulib::maths::checked_mul<std::uint64_t>(
      info->partition_entry_lba - buf_start_lba, block_size);
  if (!entry_off || *entry_off > buf.size() || info->entry_array_bytes > buf.size() - *entry_off) {
    return false;
  }

  const auto entry_span = buf.subspan(static_cast<std::size_t>(*entry_off),
                                      static_cast<std::size_t>(info->entry_array_bytes));
  return parse_gpt_entries(hdr_sector, expected_hdr_lba, entry_span, block_size, total_blocks, out);
}
}  // namespace

std::optional<GptHeaderInfo> inspect_gpt_header(std::span<const std::byte> hdr_sector,
                                                std::uint64_t expected_hdr_lba,
                                                std::uint32_t block_size,
                                                std::uint64_t total_blocks) noexcept {
  if (block_size < 512 || !std::has_single_bit(block_size) || hdr_sector.size() < block_size) {
    return std::nullopt;
  }

  GptHeader hdr{};
  std::memcpy(&hdr, hdr_sector.data(), sizeof(hdr));

  const bool usable_valid =
      hdr.first_usable_lba <= hdr.last_usable_lba && hdr.last_usable_lba < total_blocks;
  if (hdr.signature != GPT_SIGNATURE || hdr.my_lba != expected_hdr_lba || !usable_valid ||
      hdr.header_size < sizeof(GptHeader) || hdr.header_size > block_size ||
      hdr.size_of_partition_entry < sizeof(GptEntry) || hdr.num_partition_entries == 0) {
    return std::nullopt;
  }

  if (gpt_header_crc32(hdr_sector.subspan(0, hdr.header_size)) != hdr.header_crc32) {
    return std::nullopt;
  }

  const auto entry_array_bytes = ulib::maths::checked_mul<std::uint64_t>(
      hdr.num_partition_entries, hdr.size_of_partition_entry);
  if (!entry_array_bytes || *entry_array_bytes == 0) {
    return std::nullopt;
  }

  const std::uint64_t entry_array_sectors =
      ulib::maths::div_round_up<std::uint64_t>(*entry_array_bytes, block_size);
  if (hdr.partition_entry_lba >= total_blocks ||
      entry_array_sectors > total_blocks - hdr.partition_entry_lba) {
    return std::nullopt;
  }

  return GptHeaderInfo{
      .partition_entry_lba = hdr.partition_entry_lba,
      .num_partition_entries = hdr.num_partition_entries,
      .size_of_partition_entry = hdr.size_of_partition_entry,
      .entry_array_bytes = *entry_array_bytes,
      .entry_array_sectors = entry_array_sectors,
  };
}

bool parse_gpt_entries(std::span<const std::byte> hdr_sector, std::uint64_t expected_hdr_lba,
                       std::span<const std::byte> entry_bytes, std::uint32_t block_size,
                       std::uint64_t total_blocks, ulib::Vector<PartitionDesc>& out) noexcept {
  const auto info = inspect_gpt_header(hdr_sector, expected_hdr_lba, block_size, total_blocks);
  if (!info || entry_bytes.size() < info->entry_array_bytes) {
    return false;
  }

  GptHeader hdr{};
  std::memcpy(&hdr, hdr_sector.data(), sizeof(hdr));

  const auto entry_span = entry_bytes.subspan(0, static_cast<std::size_t>(info->entry_array_bytes));
  if (crc32_ieee(entry_span) != hdr.partition_entry_array_crc32) {
    return false;
  }

  for (std::uint32_t i = 0; i < info->num_partition_entries; ++i) {
    GptEntry entry{};
    const std::byte* src =
        entry_span.data() + static_cast<std::size_t>(i) * info->size_of_partition_entry;
    std::memcpy(&entry, src, sizeof(entry));

    if (is_zero_guid(entry.type_guid) || entry.last_lba < entry.first_lba ||
        entry.first_lba < hdr.first_usable_lba || entry.last_lba > hdr.last_usable_lba) {
      continue;
    }

    PartitionDesc desc{
        .index = i + 1,
        .is_gpt = true,
        .mbr_type = 0,
        .start_lba = entry.first_lba,
        .block_count = (entry.last_lba - entry.first_lba) + 1,
    };
    std::memcpy(desc.type_guid.data(), entry.type_guid, sizeof(entry.type_guid));
    std::memcpy(desc.unique_guid.data(), entry.unique_guid, sizeof(entry.unique_guid));
    (void)out.push_back(desc);
  }

  return true;
}

std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept {
  return ~crc32_ieee_update(0xFFFFFFFF, data);
}

bool has_protective_mbr(std::span<const std::byte> prefix_bytes,
                        std::uint32_t block_size) noexcept {
  if (block_size < 512 || !std::has_single_bit(block_size) || prefix_bytes.size() < 512) {
    return false;
  }

  if (std::to_integer<std::uint8_t>(prefix_bytes[510]) != 0x55 ||
      std::to_integer<std::uint8_t>(prefix_bytes[511]) != 0xAA) {
    return false;
  }

  for (std::uint32_t i = 0; i < 4; ++i) {
    MbrEntry entry{};
    std::memcpy(&entry, prefix_bytes.data() + 446 + static_cast<std::size_t>(i) * sizeof(entry),
                sizeof(entry));
    if (entry.type == 0xEEu) {
      return true;
    }
  }

  return false;
}

ulib::Vector<PartitionDesc> parse_partitions(std::span<const std::byte> prefix_bytes,
                                             std::uint32_t block_size,
                                             std::uint64_t total_blocks) noexcept {
  ulib::Vector<PartitionDesc> out{};
  if (block_size < 512 || !std::has_single_bit(block_size) || prefix_bytes.size() < block_size) {
    return out;
  }

  // Try primary GPT at LBA 1 first.
  if (parse_gpt_at(prefix_bytes, /*buf_start_lba=*/0, /*expected_hdr_lba=*/1, block_size,
                   total_blocks, out)) {
    return out;
  }

  // Fallback: legacy MBR at LBA 0.
  const auto sig0 = std::to_integer<std::uint8_t>(prefix_bytes[510]);
  const auto sig1 = std::to_integer<std::uint8_t>(prefix_bytes[511]);
  if (sig0 != 0x55 || sig1 != 0xAA) {
    return out;
  }

  for (std::uint32_t i = 0; i < 4; ++i) {
    MbrEntry entry{};
    std::memcpy(&entry, prefix_bytes.data() + 446 + static_cast<std::size_t>(i) * sizeof(entry),
                sizeof(entry));
    if (entry.type == 0 || entry.type == 0xEEu || entry.lba_count == 0) {
      continue;
    }

    const std::uint64_t start = entry.lba_start;
    const std::uint64_t count = entry.lba_count;
    if (start > total_blocks || count > total_blocks - start) {
      continue;
    }

    const PartitionDesc desc{
        .index = i + 1,
        .is_gpt = false,
        .mbr_type = entry.type,
        .start_lba = start,
        .block_count = count,
    };
    (void)out.push_back(desc);
  }

  return out;
}

ulib::Vector<PartitionDesc> parse_backup_gpt(std::span<const std::byte> suffix_bytes,
                                             std::uint64_t suffix_start_lba,
                                             std::uint32_t block_size,
                                             std::uint64_t total_blocks) noexcept {
  ulib::Vector<PartitionDesc> out{};
  if (block_size < 512 || !std::has_single_bit(block_size) || total_blocks < 2 ||
      suffix_bytes.size() < block_size) {
    return out;
  }

  (void)parse_gpt_at(suffix_bytes, suffix_start_lba, total_blocks - 1, block_size, total_blocks,
                     out);
  return out;
}
}  // namespace user::blk_mgr

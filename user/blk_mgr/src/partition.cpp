#include "blk_mgr/partition.hpp"

#include <string.h>

#include <algorithm>
#include <array>
#include <bit>
#include <maths.hpp>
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
constexpr std::uint32_t MAX_GPT_ENTRIES = 128;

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

[[nodiscard]] bool is_zero_guid(const std::uint8_t (&guid)[16]) noexcept {
  for (const std::uint8_t b : guid) {
    if (b != 0) {
      return false;
    }
  }

  return true;
}
}  // namespace

std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept {
  std::uint32_t crc = 0xFFFFFFFF;
  for (const std::byte raw : data) {
    const std::uint8_t idx = static_cast<std::uint8_t>(crc) ^ std::to_integer<std::uint8_t>(raw);
    crc = (crc >> 8) ^ CRC32_TABLE[idx];
  }

  return ~crc;
}

ulib::Vector<PartitionDesc> parse_partitions(std::span<const std::byte> prefix_bytes,
                                             std::uint32_t block_size,
                                             std::uint64_t total_blocks) noexcept {
  ulib::Vector<PartitionDesc> out{};
  if (block_size < 512 || !std::has_single_bit(block_size) || prefix_bytes.size() < block_size) {
    return out;
  }

  // Try GPT at LBA 1 first.
  if (prefix_bytes.size() >= static_cast<std::size_t>(block_size) * 2) {
    GptHeader hdr{};
    ulib::memcpy(&hdr, prefix_bytes.data() + block_size, sizeof(hdr));

    const bool usable_valid =
        hdr.first_usable_lba <= hdr.last_usable_lba && hdr.last_usable_lba < total_blocks;
    if (hdr.signature == GPT_SIGNATURE && hdr.my_lba == 1 && usable_valid &&
        hdr.header_size >= sizeof(GptHeader) && hdr.header_size <= block_size &&
        hdr.size_of_partition_entry >= sizeof(GptEntry) && hdr.num_partition_entries > 0 &&
        hdr.num_partition_entries <= MAX_GPT_ENTRIES) {
      std::array<std::byte, 512> hdr_copy{};
      if (hdr.header_size <= hdr_copy.size()) {
        ulib::memcpy(hdr_copy.data(), prefix_bytes.data() + block_size, hdr.header_size);
        ulib::memset(hdr_copy.data() + offsetof(GptHeader, header_crc32), 0, sizeof(std::uint32_t));

        const std::uint32_t computed_hdr_crc =
            crc32_ieee(std::span{hdr_copy.data(), hdr.header_size});

        const auto offset =
            ulib::maths::checked_mul<std::uint64_t>(hdr.partition_entry_lba, block_size);
        const auto bytes = ulib::maths::checked_mul<std::uint64_t>(hdr.num_partition_entries,
                                                                   hdr.size_of_partition_entry);

        const bool entries_in_bounds =
            offset
                .and_then([&](std::uint64_t off) {
                  return off <= prefix_bytes.size() ? std::optional{prefix_bytes.size() - off}
                                                    : std::nullopt;
                })
                .transform([&](std::uint64_t remaining) { return bytes && *bytes <= remaining; })
                .value_or(false);

        if (computed_hdr_crc == hdr.header_crc32 && entries_in_bounds) {
          const auto entry_span = prefix_bytes.subspan(*offset, *bytes);
          if (crc32_ieee(entry_span) == hdr.partition_entry_array_crc32) {
            for (std::uint32_t i = 0; i < hdr.num_partition_entries; ++i) {
              GptEntry entry{};
              const std::byte* src =
                  entry_span.data() + static_cast<std::size_t>(i) * hdr.size_of_partition_entry;
              ulib::memcpy(&entry, src, sizeof(entry));

              if (is_zero_guid(entry.type_guid) || entry.last_lba < entry.first_lba ||
                  entry.first_lba < hdr.first_usable_lba || entry.last_lba > hdr.last_usable_lba) {
                continue;
              }

              const std::uint64_t count = (entry.last_lba - entry.first_lba) + 1;
              const PartitionDesc desc{
                  .index = i + 1,
                  .is_gpt = true,
                  .start_lba = entry.first_lba,
                  .block_count = count,
              };
              (void)out.push_back(desc);
            }

            return out;
          }
        }
      }
    }
  }

  // Fallback: legacy MBR at LBA 0.
  const auto sig0 = std::to_integer<std::uint8_t>(prefix_bytes[510]);
  const auto sig1 = std::to_integer<std::uint8_t>(prefix_bytes[511]);
  if (sig0 != 0x55 || sig1 != 0xAA) {
    return out;
  }

  for (std::uint32_t i = 0; i < 4; ++i) {
    MbrEntry entry{};
    ulib::memcpy(&entry, prefix_bytes.data() + 446 + static_cast<std::size_t>(i) * sizeof(entry),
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
        .start_lba = start,
        .block_count = count,
    };
    (void)out.push_back(desc);
  }

  return out;
}
}  // namespace user::blk_mgr

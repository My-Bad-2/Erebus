export module erebus.orbis:format_ops;

import std;
export import :format;
export import :registry;

export namespace orbis {
[[nodiscard]] std::uint64_t dir_name_hash(const std::array<std::uint64_t, 2>& seed,
                                          std::string_view name) noexcept;

[[nodiscard]] Checksum256 compute_superblock_checksum(const SuperBlock& sb) noexcept;

[[nodiscard]] bool verify_superblock_checksum(const SuperBlock& sb) noexcept;

[[nodiscard]] Checksum128 compute_wal_epoch_seed(const Uuid& uuid,
                                                 std::uint64_t generation) noexcept;

[[nodiscard]] Checksum128 compute_wal_frame_checksum(const WalFrameHeader& hdr,
                                                     std::span<const std::byte> payload) noexcept;

[[nodiscard]] Checksum128 compute_wal_shard_seed(const Uuid& uuid, std::uint64_t generation,
                                                 std::uint32_t shard_id) noexcept;

[[nodiscard]] Checksum256 compute_fsverity_digest(const FsVerityDescriptor& desc) noexcept;

[[nodiscard]] std::optional<DecodedExtent> decode_extent_payload(
    std::span<const std::byte> raw) noexcept;

[[nodiscard]] std::span<const std::byte> encode_extent_payload(
    const DecodedExtent& de, std::span<std::byte, MAX_EXTENT_RECORD_BYTES> buf) noexcept;

// Invokes fn(stripe_idx, device_id, physical_lba, stored_blocks) for primary (0) and each
// cross-device replica stripe (1..replica_count).
template <typename Fn>
constexpr void for_each_extent_stripe(const DecodedExtent& de, Fn&& fn) noexcept {
  std::uint32_t pblks = de.primary_stored_blocks();
  if (pblks > 0 && de.ext.physical_lba != 0) {
    fn(std::uint8_t{0}, de.ext.device_id, de.ext.physical_lba, pblks);
  }

  std::uint32_t rblks = de.replica_stored_blocks();
  if (rblks == 0) {
    return;
  }

  std::size_t count = std::min<std::size_t>(de.replica_count, MAX_EXTENT_REPLICAS);
  for (std::size_t i = 0; i < count; ++i) {
    if (de.replicas[i].physical_lba != 0) {
      fn(static_cast<std::uint8_t>(i + 1), de.replicas[i].device_id, de.replicas[i].physical_lba,
         rblks);
    }
  }
}

[[nodiscard]] std::optional<std::uint8_t> find_extent_stripe_index(const DecodedExtent& de,
                                                                   std::uint16_t device_id,
                                                                   std::uint64_t lba) noexcept;

[[nodiscard]] bool extent_uses_device(const DecodedExtent& de, std::uint16_t device_id) noexcept;

void xor_block_inplace(std::span<std::byte, BLOCK_SIZE> dst,
                       std::span<const std::byte, BLOCK_SIZE> src) noexcept;
}  // namespace orbis
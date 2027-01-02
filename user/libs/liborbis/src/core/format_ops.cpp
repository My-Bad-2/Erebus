module;

#include <cstddef>

module erebus.orbis;

import std;
import erebus.base;
import erebus.crypto;
import erebus.libc;
import :format;
import :registry;

namespace orbis {
std::uint64_t dir_name_hash(const std::array<std::uint64_t, 2>& seed,
                            std::string_view name) noexcept {
  auto bytes = std::as_bytes(std::span{name.data(), name.size()});
  return ulib::crypto::SipHash24::hash64(seed[0], seed[1], bytes);
}

Checksum256 compute_superblock_checksum(const SuperBlock& sb) noexcept {
  auto bytes = std::as_bytes(std::span{&sb, 1}).first(offsetof(SuperBlock, sb_checksum));
  return ulib::crypto::Blake3::hash<32>(bytes);
}

bool verify_superblock_checksum(const SuperBlock& sb) noexcept {
  if (sb.magic != SUPERBLOCK_MAGIC || sb.version != FORMAT_VERSION ||
      sb.sector_size != BLOCK_SIZE || sb.node_size_bytes != BLOCK_SIZE ||
      !is_supported_csum_algo(sb.default_csum_algo)) {
    return false;
  }

  return compute_superblock_checksum(sb) == sb.sb_checksum;
}

Checksum128 compute_wal_epoch_seed(const Uuid& uuid, std::uint64_t generation) noexcept {
  std::array<std::byte, sizeof(Uuid) + sizeof(std::uint64_t)> buf{};
  std::memcpy(buf.data(), uuid.data(), uuid.size());
  ulib::endian::store_le64(std::span{buf}.subspan(uuid.size()).first<8>(), generation);
  return ulib::crypto::Blake3::hash<16>(buf);
}

Checksum128 compute_wal_frame_checksum(const WalFrameHeader& hdr,
                                       std::span<const std::byte> payload) noexcept {
  ulib::crypto::Blake3 h{};
  h.update(std::as_bytes(std::span{&hdr, 1}).first(offsetof(WalFrameHeader, frame_checksum)));
  if (!payload.empty()) {
    h.update(payload);
  }

  Checksum128 out{};
  h.finalize(out);
  return out;
}

Checksum128 compute_wal_shard_seed(const Uuid& uuid, std::uint64_t generation,
                                   std::uint32_t shard_id) noexcept {
  if (shard_id == 0) {
    return compute_wal_epoch_seed(uuid, generation);
  }

  std::array<std::byte, sizeof(Uuid) + sizeof(std::uint64_t) + sizeof(std::uint32_t)> buf{};
  std::memcpy(buf.data(), uuid.data(), uuid.size());

  std::span buf_view{buf};
  ulib::endian::store_le64(buf_view.subspan(uuid.size()).first<8>(), generation);
  ulib::endian::store_le32(buf_view.subspan(uuid.size() + 8).first<4>(), shard_id);
  return ulib::crypto::Blake3::hash<16>(buf);
}

Checksum256 compute_fsverity_digest(const FsVerityDescriptor& desc) noexcept {
  return ulib::crypto::Blake3::hash_derive_key<32>("orbis v1 fsverity-digest",
                                                   std::as_bytes(std::span{&desc, 1}));
}

std::optional<DecodedExtent> decode_extent_payload(std::span<const std::byte> raw) noexcept {
  if (raw.size() < sizeof(ExtentPtr)) {
    return std::nullopt;
  }

  std::size_t rem = raw.size() - sizeof(ExtentPtr);
  if ((rem % sizeof(StripeReplica)) != 0) {
    return std::nullopt;
  }

  std::size_t count = rem / sizeof(StripeReplica);
  if (count > MAX_EXTENT_REPLICAS) {
    return std::nullopt;
  }

  DecodedExtent out{};
  std::memcpy(&out.ext, raw.data(), sizeof(ExtentPtr));
  out.replica_count = static_cast<std::uint8_t>(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::memcpy(&out.replicas[i], raw.data() + sizeof(ExtentPtr) + i * sizeof(StripeReplica),
                sizeof(StripeReplica));
  }

  return out;
}

std::span<const std::byte> encode_extent_payload(
    const DecodedExtent& de, std::span<std::byte, MAX_EXTENT_RECORD_BYTES> buf) noexcept {
  std::memcpy(buf.data(), &de.ext, sizeof(ExtentPtr));
  std::size_t count = std::min<std::size_t>(de.replica_count, MAX_EXTENT_REPLICAS);
  for (std::size_t i = 0; i < count; ++i) {
    std::memcpy(buf.data() + sizeof(ExtentPtr) + i * sizeof(StripeReplica), &de.replicas[i],
                sizeof(StripeReplica));
  }

  return std::span<const std::byte>{buf.data(), sizeof(ExtentPtr) + count * sizeof(StripeReplica)};
}

std::optional<std::uint8_t> find_extent_stripe_index(const DecodedExtent& de,
                                                     std::uint16_t device_id,
                                                     std::uint64_t lba) noexcept {
  if (de.ext.device_id == device_id && de.ext.physical_lba == lba) {
    return std::uint8_t{0};
  }

  std::size_t count = std::min<std::size_t>(de.replica_count, MAX_EXTENT_REPLICAS);
  for (std::size_t i = 0; i < count; ++i) {
    if (de.replicas[i].device_id == device_id && de.replicas[i].physical_lba == lba) {
      return static_cast<std::uint8_t>(i + 1);
    }
  }

  return std::nullopt;
}

bool extent_uses_device(const DecodedExtent& de, std::uint16_t device_id) noexcept {
  if (de.ext.device_id == device_id) {
    return true;
  }

  std::size_t count = std::min<std::size_t>(de.replica_count, MAX_EXTENT_REPLICAS);
  for (std::size_t i = 0; i < count; ++i) {
    if (de.replicas[i].device_id == device_id) {
      return true;
    }
  }

  return false;
}

void xor_block_inplace(std::span<std::byte, BLOCK_SIZE> dst,
                       std::span<const std::byte, BLOCK_SIZE> src) noexcept {
  for (std::size_t off = 0; off < BLOCK_SIZE; off += sizeof(std::uint64_t)) {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::memcpy(&a, dst.data() + off, sizeof(a));
    std::memcpy(&b, src.data() + off, sizeof(b));
    a ^= b;
    std::memcpy(dst.data() + off, &a, sizeof(a));
  }
}
}  // namespace orbis
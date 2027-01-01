module;

#include <macros/compiler.h>

#include <cstddef>

export module erebus.orbis:format;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.crypto;

export namespace orbis {
consteval std::uint32_t make_magic4(const char (&s)[5]) noexcept {
  return static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[0])) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[3])) << 24);
}

consteval std::uint64_t make_magic8(const char (&s)[9]) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(s[i])) << (8 * i);
  }

  return v;
}

inline constexpr std::uint64_t SUPERBLOCK_MAGIC = make_magic8("ORBISFS\0");
inline constexpr std::uint32_t NODE_MAGIC = make_magic4("ORBN");
inline constexpr std::uint32_t WAL_MAGIC = make_magic4("ORWL");
inline constexpr std::uint32_t FORMAT_VERSION = 1;
inline constexpr std::uint8_t RECORD_VERSION = 1;

inline constexpr std::uint32_t BLOCK_SIZE = 4096;
inline constexpr std::uint64_t RESERVED_HEADER_BYTES = 64 * 1024;
inline constexpr std::uint64_t SB_SLOT0_LBA = RESERVED_HEADER_BYTES / BLOCK_SIZE;  // LBA 16
inline constexpr std::uint64_t MIN_VOLUME_BLOCKS = 128;
inline constexpr std::uint64_t DEFAULT_SEGMENT_BYTES = 16 * 1024 * 1024;
inline constexpr std::uint64_t MIN_SEGMENT_BYTES = 4 * 1024 * 1024;
inline constexpr std::uint64_t MAX_SEGMENT_BYTES = 64 * 1024 * 1024;
inline constexpr std::uint32_t MAX_EXTENT_BLOCKS = 16;  // 64 KiB max multi-block extent
// Mirror3 worst case
inline constexpr std::uint32_t MAX_STORED_EXTENT_BLOCKS = MAX_EXTENT_BLOCKS * 3;
inline constexpr std::uint64_t MAX_EXTENT_BYTES = MAX_EXTENT_BLOCKS * BLOCK_SIZE;
inline constexpr std::size_t MAX_INLINE_DATA_BYTES = 2048;
inline constexpr std::size_t MAX_NAME_LEN = 255;

// Object IDs 0..255 are reserved for system objects (Spec 3.3).
inline constexpr std::uint64_t ROOT_INODE_ID = 1;
inline constexpr std::uint64_t ALLOC_FREE_OBJECT_ID = 2;
inline constexpr std::uint64_t ORPHAN_OBJECT_ID = 3;
inline constexpr std::uint64_t SNAP_OBJECT_ID = 4;
inline constexpr std::uint64_t REFCOUNT_OBJECT_ID = 5;
inline constexpr std::uint64_t DEDUP_OBJECT_ID = 6;
inline constexpr std::uint64_t DEVICE_TABLE_OBJECT_ID = 7;
inline constexpr std::uint64_t RMAP_OBJECT_ID = 8;
inline constexpr std::uint64_t FIRST_USER_INODE_ID = 256;

inline constexpr std::uint32_t WAL_SHARD_COUNT = 4;
inline constexpr std::size_t MAX_XATTR_NAME_LEN = MAX_NAME_LEN;
inline constexpr std::size_t MAX_XATTR_VALUE_BYTES = 1536;
inline constexpr std::size_t MAX_ACL_ENTRIES = 64;
inline constexpr std::size_t MAX_SNAPSHOT_NAME_LEN = 64;
inline constexpr std::uint64_t UTIME_OMIT = std::numeric_limits<std::uint64_t>::max();
inline constexpr std::uint64_t UTIME_NOW = UTIME_OMIT - 1;

inline constexpr std::uint32_t CRYPTO_HEADER_VERSION = 1;
inline constexpr std::size_t VOLUME_KEY_BYTES = 32;

inline constexpr std::uint32_t FSVERITY_VERSION = 1;
inline constexpr std::uint32_t FSVERITY_BLOCK_SIZE = BLOCK_SIZE;
inline constexpr std::uint64_t VERITY_POLICY_OFFSET = 1;
inline constexpr std::uint64_t STORAGE_POLICY_OFFSET = 0;
inline constexpr std::uint64_t VOLUME_QUOTA_ID = 0;
inline constexpr std::uint8_t TREE_PTR_FLAG_DUP_META = 1u << 0;
inline constexpr std::uint8_t TREE_PTR_FLAG_CROSS_DEV_DUP = 1u << 1;

// 64 KiB directory-grouped read-ahead slab
inline constexpr std::uint32_t SMALL_FILE_SLAB_BLOCKS = 16;
inline constexpr std::uint64_t SMALL_FILE_SLAB_BYTES = SMALL_FILE_SLAB_BLOCKS * BLOCK_SIZE;

// 2..16 KiB files coalesce into 64 KiB slabs
inline constexpr std::uint32_t SMALL_FILE_MAX_BLOCKS = 4;
inline constexpr std::size_t ALLOC_STREAM_COUNT = 3;

using Checksum128 = std::array<std::byte, 16>;
using Checksum256 = std::array<std::byte, 32>;
using Uuid = std::array<std::byte, 16>;

using VolumeKey = std::array<std::byte, VOLUME_KEY_BYTES>;
using VolumeKeyView = std::span<const std::byte, VOLUME_KEY_BYTES>;

// Orbis GPT Partition Type GUID (mixed-endian on disk): 8B88EDE5-601E-5085-B29E-428CB6B5917F
inline constexpr std::array<std::uint8_t, 16> ORBIS_GPT_TYPE_GUID = {
    0xE5, 0xED, 0x88, 0x8B,             // 8B88EDE5 (LE)
    0x1E, 0x60,                         // 601E     (LE)
    0x85, 0x50,                         // 5085     (LE)
    0xB2, 0x9E,                         // B29E     (BE)
    0x42, 0x8C, 0xB6, 0xB5, 0x91, 0x7F  // 428CB6B5917F (BE)
};

enum class CompatFlags : std::uint64_t {
  None = 0,
  DirSeqIndex = 1ul << 0,
  WalV1 = 1ul << 1,
};

enum class RoCompatFlags : std::uint64_t {
  None = 0,
  Quotas = 1ul << 0,
  DedupHints = 1ul << 1,
};

enum class IncompatFlags : std::uint64_t {
  None = 0,
  Blake3Checksums = 1ul << 0,
  InlineData = 1ul << 1,
  ExtentRefcounts = 1ul << 2,
  ShadowExtents = 1ul << 3,
  Compression = 1ul << 4,
  Encryption = 1ul << 5,
};

enum class CsumAlgo : std::uint16_t {
  Crc32c = 1,
  XxHash3_128 = 2,
  Blake3 = 3,
};

enum class EncAlgo : std::uint16_t {
  None = 0,
  Aes256GcmSiv = 1,
  XChaCha20Poly1305 = 2,
};

[[nodiscard]] constexpr bool is_encrypted_enc_algo(EncAlgo algo) noexcept {
  return algo == EncAlgo::XChaCha20Poly1305 || algo == EncAlgo::Aes256GcmSiv;
}

[[nodiscard]] constexpr bool is_supported_enc_algo(EncAlgo algo) noexcept {
  return algo == EncAlgo::None || is_encrypted_enc_algo(algo);
}

[[nodiscard]] inline bool aead_seal_in_place(EncAlgo algo, VolumeKeyView key,
                                             std::span<const std::byte, 24> nonce24,
                                             std::span<const std::byte> aad,
                                             std::span<std::byte> data,
                                             std::span<std::byte, 16> tag_out) noexcept {
  switch (algo) {
    case EncAlgo::Aes256GcmSiv:
      ulib::crypto::aes256_gcm_siv::seal_in_place(key, nonce24.first<12>(), aad, data, tag_out);
      return true;
    case EncAlgo::XChaCha20Poly1305:
      ulib::crypto::xchacha20_poly1305::seal_in_place(key, nonce24, aad, data, tag_out);
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool aead_verify_tag(EncAlgo algo, VolumeKeyView key,
                                          std::span<const std::byte, 24> nonce24,
                                          std::span<const std::byte> aad,
                                          std::span<const std::byte> ct,
                                          std::span<const std::byte, 16> tag) noexcept {
  switch (algo) {
    case EncAlgo::Aes256GcmSiv:
      return ulib::crypto::aes256_gcm_siv::verify_tag(key, nonce24.first<12>(), aad, ct, tag);
    case EncAlgo::XChaCha20Poly1305:
      return ulib::crypto::xchacha20_poly1305::verify_tag(key, nonce24, aad, ct, tag);
    default:
      return false;
  }
}

[[nodiscard]] inline bool aead_open_in_place(EncAlgo algo, VolumeKeyView key,
                                             std::span<const std::byte, 24> nonce24,
                                             std::span<const std::byte> aad,
                                             std::span<std::byte> data,
                                             std::span<const std::byte, 16> tag) noexcept {
  switch (algo) {
    case EncAlgo::Aes256GcmSiv:
      return ulib::crypto::aes256_gcm_siv::open_in_place(key, nonce24.first<12>(), aad, data, tag);
    case EncAlgo::XChaCha20Poly1305:
      return ulib::crypto::xchacha20_poly1305::open_in_place(key, nonce24, aad, data, tag);
    default:
      ulib::crypto::secure_zero(data);
      return false;
  }
}

enum class CompressionCodec : std::uint8_t {
  None = 0,
  Lz4 = 1,
};

enum class AllocStream : std::uint8_t {
  Hot = 0,   // CoW B+ Tree metadata, small-file slabs, small random overwrites
  Warm = 1,  // Regular user data extents
  Cold = 2,  // Large sequential bulk writes, compacted extents, archival data
};

enum class DeviceTier : std::uint8_t {
  NvmeFast = 0,
  ZnsZone = 1,
  CapacityHdd = 2,
  ObjectS3 = 3,
};

enum class RedundancyProfile : std::uint8_t {
  Single = 0,
  DupMeta = 1,
  Mirror2 = 2,
  Mirror3 = 3,
  EcRs = 4,
};

enum class VolumePolicyFlags : std::uint32_t {
  None = 0,
  StrictConfidential = 1u << 0,  // Disables compression on encrypted extents (CRIME/BREACH defense)
  DupMeta = 1u << 1,             // Single-disk 2x metadata node replication with read self-healing
};

enum class KeyFlags : std::uint8_t {
  None = 0,
  CaseFolded = 1u << 0,
  Whiteout = 1u << 1,
  OpaqueDir = 1u << 2,
};

enum class ValFlags : std::uint8_t {
  None = 0,
  Tombstone = 1u << 0,
  Compressed = 1u << 1,
  Encrypted = 1u << 2,
  Unwritten = 1u << 3,
  Offline = 1u << 4,
};

enum class InodeFlags : std::uint32_t {
  None = 0,
  Hidden = 1u << 0,
  System = 1u << 1,
  Archive = 1u << 2,
  Immutable = 1u << 3,
  Offline = 1u << 4,
  FsVerity = 1u << 5,
};

enum class WalFlags : std::uint8_t {
  None = 0,
  Commit = 1u << 0,
  Abort = 1u << 1,
  Checkpoint = 1u << 2,
};

enum class WalRecordOp : std::uint8_t {
  Put = 1,
  Erase = 2,
};

enum class RecordType : std::uint8_t {
  Inode = 1,
  DirEnt = 2,
  Extent = 3,
  InlineData = 4,
  Xattr = 5,
  Acl = 6,
  Orphan = 7,
  Quota = 8,
  Policy = 9,
  Refcount = 10,
  DirSeq = 11,
  DedupHint = 12,
  FreeExtent = 13,
  DeviceDesc = 14,
  Rmap = 15,
};

enum class FileType : std::uint8_t {
  Unknown = 0,
  Regular = 1,
  Directory = 2,
  Symlink = 3,
};

enum class AclTag : std::uint8_t {
  Owner = 1,
  Group = 2,
  Everyone = 3,
  User = 4,
  GroupId = 5,
};

enum class AclType : std::uint8_t {
  Allow = 0,
  Deny = 1,
};

enum class AclPerm : std::uint32_t {
  None = 0,
  Read = 1u << 0,
  Write = 1u << 1,
  Execute = 1u << 2,
  Append = 1u << 3,
  Delete = 1u << 4,
  ReadAttr = 1u << 5,
  WriteAttr = 1u << 6,
  ReadAcl = 1u << 7,
  WriteAcl = 1u << 8,
  All = 0x1FF,
};

enum class WorkloadProfile : std::uint8_t {
  DefaultBalanced = 0,
  LowLatencyOltp = 1,
  SequentialBulk = 2,
  ArchiveImmutable = 3,
};

enum class PolicyFieldMask : std::uint32_t {
  None = 0,
  Profile = 1u << 0,
  Compression = 1u << 1,
  Stream = 1u << 2,
  Tier = 1u << 3,
  Redundancy = 1u << 4,
  DedupOptIn = 1u << 5,
  StrictConfidential = 1u << 6,
};

enum class DeviceState : std::uint8_t {
  Online = 0,
  Degraded = 1,
  Draining = 2,
  Offline = 3,
};

enum class DeviceCapFlags : std::uint32_t {
  None = 0,
  Fdp = 1u << 0,
  Zns = 1u << 1,
  Trim = 1u << 2,
  VolatileCache = 1u << 3,
};
}  // namespace orbis

export namespace erebus {
template <>
struct enable_bitmask_ops<orbis::CompatFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::RoCompatFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::IncompatFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::KeyFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::ValFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::InodeFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::WalFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::AclPerm> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::VolumePolicyFlags> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::PolicyFieldMask> : std::true_type {};

template <>
struct enable_bitmask_ops<orbis::DeviceCapFlags> : std::true_type {};
}  // namespace erebus

export namespace orbis {
inline constexpr auto SUPPORTED_COMPAT_FLAGS = CompatFlags::DirSeqIndex | CompatFlags::WalV1;
inline constexpr auto SUPPORTED_RO_COMPAT_FLAGS = RoCompatFlags::Quotas | RoCompatFlags::DedupHints;
inline constexpr auto SUPPORTED_INCOMPAT_FLAGS =
    IncompatFlags::Blake3Checksums | IncompatFlags::InlineData | IncompatFlags::ExtentRefcounts |
    IncompatFlags::ShadowExtents | IncompatFlags::Compression | IncompatFlags::Encryption;

inline constexpr std::uint32_t MODE_TYPE_MASK = 0170000;
inline constexpr std::uint32_t MODE_IFREG = 0100000;
inline constexpr std::uint32_t MODE_IFDIR = 0040000;
inline constexpr std::uint32_t MODE_IFLNK = 0120000;
inline constexpr std::uint32_t MODE_PERM_MASK = 0007777;

// On-disk structures: strictly little-endian, explicitly padded, zero implicit padding.
static_assert(std::endian::native == std::endian::little);

struct TreePtr {
  std::uint16_t device_id{0};
  std::uint8_t level{0};
  std::uint8_t flags{0};
  std::uint32_t byte_len{BLOCK_SIZE};
  std::uint64_t lba{0};
  std::uint64_t generation{0};
  Checksum128 checksum{};
  std::uint16_t mirror_device_id{0};
  std::uint16_t mirror_reserved0{0};
  std::uint32_t mirror_reserved1{0};
  std::uint64_t mirror_lba{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return lba == 0; }
  [[nodiscard]] constexpr bool is_dup_meta() const noexcept {
    return (flags & (TREE_PTR_FLAG_DUP_META | TREE_PTR_FLAG_CROSS_DEV_DUP)) != 0;
  }

  [[nodiscard]] constexpr bool is_cross_dev_dup() const noexcept {
    return (flags & TREE_PTR_FLAG_CROSS_DEV_DUP) != 0 && mirror_device_id != 0;
  }

  [[nodiscard]] constexpr std::uint64_t primary_block_count() const noexcept {
    return ((flags & TREE_PTR_FLAG_DUP_META) != 0 && !is_cross_dev_dup()) ? 2u : 1u;
  }
};
static_assert(sizeof(TreePtr) == 56);
static_assert(std::is_trivially_copyable_v<TreePtr>);
static_assert(std::has_unique_object_representations_v<TreePtr>);

// 96-byte KEK-wrapped Subvolume Master Key (SMK) and volume transform policy.
struct VolumeCryptoHeader {
  std::uint32_t version{0};  // 0 = unencrypted, 1 = AEAD-wrapped SMK (default_enc_algo)
  std::uint32_t key_epoch{0};
  CompressionCodec default_compression{CompressionCodec::None};
  std::uint8_t reserved0{};
  std::uint16_t reserved1{};
  VolumePolicyFlags policy_flags{VolumePolicyFlags::None};
  std::array<std::byte, 24> smk_wrap_nonce{};
  VolumeKey wrapped_smk{};
  Checksum128 smk_wrap_tag{};
  std::uint32_t kek_epoch{0};
  std::uint32_t reserved2{0};
};
static_assert(sizeof(VolumeCryptoHeader) == 96);
static_assert(std::is_trivially_copyable_v<VolumeCryptoHeader>);
static_assert(std::has_unique_object_representations_v<VolumeCryptoHeader>);

struct SuperBlock {
  std::uint64_t magic{SUPERBLOCK_MAGIC};
  std::uint32_t version{FORMAT_VERSION};
  std::uint32_t sector_size{BLOCK_SIZE};
  std::uint32_t segment_size_mib{static_cast<std::uint32_t>(DEFAULT_SEGMENT_BYTES / (1024 * 1024))};
  std::uint32_t node_size_bytes{BLOCK_SIZE};

  Uuid uuid{};
  std::array<std::uint64_t, 2> hash_seed{};
  std::uint64_t generation{0};
  std::uint64_t last_global_lsn{0};

  std::uint64_t compat_flags{0};
  std::uint64_t ro_compat_flags{0};
  std::uint64_t incompat_flags{0};

  std::uint64_t total_sectors{0};
  std::uint64_t segment_sectors{0};
  std::uint64_t total_segments{0};
  std::uint64_t reserved_meta_segs{0};

  std::uint64_t next_object_id{FIRST_USER_INODE_ID};
  std::uint64_t next_alloc_lba{0};
  std::uint64_t free_block_count{0};
  std::uint64_t next_extent_gen{1};

  TreePtr main_root{};
  TreePtr alloc_root{};
  TreePtr snap_root{};
  TreePtr device_table_ptr{};

  std::uint64_t wal_head_lsn{0};
  std::uint64_t wal_ring_start_lba{0};
  std::uint32_t wal_ring_blocks{0};
  CsumAlgo default_csum_algo{CsumAlgo::Blake3};
  EncAlgo default_enc_algo{EncAlgo::None};

  std::array<char, 64> label{};
  VolumeCryptoHeader crypto{};
  TreePtr rmap_root{};
  std::array<std::uint8_t, 3440> reserved{};
  Checksum256 sb_checksum{};
};
static_assert(sizeof(SuperBlock) == 4096);
static_assert(offsetof(SuperBlock, sb_checksum) == 4064);
static_assert(std::is_trivially_copyable_v<SuperBlock>);
static_assert(std::has_unique_object_representations_v<SuperBlock>);

struct Key {
  std::uint64_t object_id{0};
  std::uint64_t offset_or_hash{0};
  std::uint32_t snapshot_id{0};
  std::uint16_t disambiguator{0};
  RecordType record_type{RecordType::Inode};
  KeyFlags key_flags{KeyFlags::None};

  // key_flags is excluded so lookups match regardless of metadata flags (e.g. CaseFolded).
  [[nodiscard]] constexpr std::strong_ordering operator<=>(const Key& rhs) const noexcept {
    auto c = object_id <=> rhs.object_id;
    if (c != 0) {
      return c;
    }

    c = static_cast<std::uint8_t>(record_type) <=> static_cast<std::uint8_t>(rhs.record_type);
    if (c != 0) {
      return c;
    }

    c = offset_or_hash <=> rhs.offset_or_hash;
    if (c != 0) {
      return c;
    }

    c = disambiguator <=> rhs.disambiguator;
    if (c != 0) {
      return c;
    }

    return snapshot_id <=> rhs.snapshot_id;
  }

  [[nodiscard]] constexpr bool operator==(const Key& rhs) const noexcept {
    return (*this <=> rhs) == 0;
  }
};
static_assert(sizeof(Key) == 24);
static_assert(std::is_trivially_copyable_v<Key>);
static_assert(std::has_unique_object_representations_v<Key>);

struct ValHeader {
  std::uint8_t record_version{RECORD_VERSION};
  ValFlags val_flags{ValFlags::None};
  std::uint16_t reserved{0};
  std::uint32_t payload_len{0};
};
static_assert(sizeof(ValHeader) == 8);
static_assert(std::is_trivially_copyable_v<ValHeader>);
static_assert(std::has_unique_object_representations_v<ValHeader>);

struct NodeHeader {
  std::uint32_t magic{NODE_MAGIC};
  std::uint16_t level{0};
  std::uint16_t item_count{0};
  std::uint64_t generation{0};
  std::uint64_t self_lba{0};
  std::uint16_t free_offset{sizeof(NodeHeader)};
  std::uint16_t data_offset{BLOCK_SIZE};
  std::uint32_t flags{0};
  std::array<std::uint8_t, 32> reserved{};
};
static_assert(sizeof(NodeHeader) == 64);
static_assert(std::is_trivially_copyable_v<NodeHeader>);
static_assert(std::has_unique_object_representations_v<NodeHeader>);

struct LeafSlot {
  Key key{};
  std::uint16_t val_offset{0};
  std::uint16_t val_len{0};
  std::uint32_t reserved{0};
};
static_assert(sizeof(LeafSlot) == 32);
static_assert(std::is_trivially_copyable_v<LeafSlot>);
static_assert(std::has_unique_object_representations_v<LeafSlot>);

struct InternalSlot {
  Key min_key{};
  TreePtr child{};
};
static_assert(sizeof(InternalSlot) == 80);
static_assert(std::is_trivially_copyable_v<InternalSlot>);
static_assert(std::has_unique_object_representations_v<InternalSlot>);

struct InodeVal {
  std::uint64_t object_id{0};
  std::uint64_t size{0};
  std::uint64_t blocks{0};
  std::uint64_t atime_ns{0};
  std::uint64_t mtime_ns{0};
  std::uint64_t ctime_ns{0};
  std::uint64_t crtime_ns{0};
  std::uint64_t next_dir_seq{1};
  std::uint32_t mode{0};
  std::uint32_t nlink{0};
  std::uint32_t uid{0};
  std::uint32_t gid{0};
  InodeFlags flags{InodeFlags::None};
  std::uint32_t reserved{0};

  [[nodiscard]] constexpr bool is_dir() const noexcept {
    return (mode & MODE_TYPE_MASK) == MODE_IFDIR;
  }

  [[nodiscard]] constexpr bool is_reg() const noexcept {
    return (mode & MODE_TYPE_MASK) == MODE_IFREG;
  }

  [[nodiscard]] constexpr bool is_symlink() const noexcept {
    return (mode & MODE_TYPE_MASK) == MODE_IFLNK;
  }

  [[nodiscard]] constexpr bool is_immutable() const noexcept {
    return erebus::has_flag(flags, InodeFlags::Immutable);
  }
};
static_assert(sizeof(InodeVal) == 88);
static_assert(std::is_trivially_copyable_v<InodeVal>);
static_assert(std::has_unique_object_representations_v<InodeVal>);

struct DirEntValHeader {
  std::uint64_t target_ino{0};
  std::uint64_t dir_seq{0};
  std::uint16_t name_len{0};
  FileType file_type{FileType::Unknown};
  std::array<std::uint8_t, 5> reserved{};
};
static_assert(sizeof(DirEntValHeader) == 24);
static_assert(std::is_trivially_copyable_v<DirEntValHeader>);
static_assert(std::has_unique_object_representations_v<DirEntValHeader>);

struct DirSeqVal {
  std::uint64_t name_hash{0};
  std::uint16_t disambiguator{0};
  std::uint16_t reserved0{0};
  std::uint32_t reserved1{0};
};
static_assert(sizeof(DirSeqVal) == 16);
static_assert(std::is_trivially_copyable_v<DirSeqVal>);
static_assert(std::has_unique_object_representations_v<DirSeqVal>);

// Spec 3.5: 48-byte extent descriptor supporting shadow slicing and multi-block extents.
struct ExtentPtr {
  std::uint16_t device_id{0};
  std::uint8_t tier_and_profile{0};
  std::uint8_t codec_and_crypto{0};
  std::uint32_t physical_len{0};
  std::uint64_t physical_lba{0};
  std::uint64_t logical_len{0};
  std::uint64_t generation{0};
  Checksum128 checksum{};
};
static_assert(sizeof(ExtentPtr) == 48);
static_assert(std::is_trivially_copyable_v<ExtentPtr>);
static_assert(std::has_unique_object_representations_v<ExtentPtr>);

[[nodiscard]] constexpr std::uint8_t pack_codec_and_crypto(CompressionCodec codec,
                                                           EncAlgo enc) noexcept {
  return static_cast<std::uint8_t>((static_cast<std::uint8_t>(codec) << 4) |
                                   (static_cast<std::uint8_t>(enc) & 0x0F));
}

[[nodiscard]] constexpr CompressionCodec extent_compression(const ExtentPtr& ext) noexcept {
  return static_cast<CompressionCodec>((ext.codec_and_crypto >> 4) & 0x0F);
}

[[nodiscard]] constexpr EncAlgo extent_encryption(const ExtentPtr& ext) noexcept {
  return static_cast<EncAlgo>(ext.codec_and_crypto & 0x0F);
}

[[nodiscard]] constexpr std::uint8_t pack_tier_and_profile(DeviceTier tier,
                                                           RedundancyProfile profile) noexcept {
  return static_cast<std::uint8_t>((static_cast<std::uint8_t>(tier) << 4) |
                                   (static_cast<std::uint8_t>(profile) & 0x0F));
}

[[nodiscard]] constexpr DeviceTier extent_tier(const ExtentPtr& ext) noexcept {
  return static_cast<DeviceTier>((ext.tier_and_profile >> 4) & 0x0F);
}

[[nodiscard]] constexpr RedundancyProfile extent_redundancy(const ExtentPtr& ext) noexcept {
  return static_cast<RedundancyProfile>(ext.tier_and_profile & 0x0F);
}

struct FreeExtent {
  std::uint64_t lba{0};
  std::uint64_t count{0};
};
static_assert(sizeof(FreeExtent) == 16);
static_assert(std::is_trivially_copyable_v<FreeExtent>);
static_assert(std::has_unique_object_representations_v<FreeExtent>);

struct OrphanVal {
  std::uint64_t inode_id{0};
};
static_assert(sizeof(OrphanVal) == 8);
static_assert(std::is_trivially_copyable_v<OrphanVal>);
static_assert(std::has_unique_object_representations_v<OrphanVal>);

// Spec 4.1: 64-byte causal WAL frame header; frame_checksum covers [0..48) + payload.
struct WalFrameHeader {
  std::uint32_t magic{WAL_MAGIC};
  std::uint32_t payload_bytes{0};
  std::uint64_t global_lsn{0};
  std::uint64_t epoch_gen{0};
  std::uint32_t shard_id{0};
  std::uint32_t tx_flags_and_count{0};
  Checksum128 prev_frame_hash{};
  Checksum128 frame_checksum{};

  [[nodiscard]] constexpr WalFlags tx_flags() const noexcept {
    return static_cast<WalFlags>((tx_flags_and_count >> 24) & 0xFF);
  }

  [[nodiscard]] constexpr std::uint32_t record_count() const noexcept {
    return tx_flags_and_count & 0x00FFFFFF;
  }

  [[nodiscard]] static constexpr std::uint32_t pack_flags_and_count(WalFlags flags,
                                                                    std::uint32_t count) noexcept {
    return (static_cast<std::uint32_t>(flags) << 24) | (count & 0x00FFFFFF);
  }
};
static_assert(sizeof(WalFrameHeader) == 64);
static_assert(offsetof(WalFrameHeader, frame_checksum) == 48);
static_assert(std::is_trivially_copyable_v<WalFrameHeader>);
static_assert(std::has_unique_object_representations_v<WalFrameHeader>);

struct WalRecordHeader {
  Key key{};
  WalRecordOp op{WalRecordOp::Put};
  std::uint8_t flags{0};
  std::uint16_t val_len{0};
  std::uint32_t reserved{0};
};
static_assert(sizeof(WalRecordHeader) == 32);
static_assert(std::is_trivially_copyable_v<WalRecordHeader>);
static_assert(std::has_unique_object_representations_v<WalRecordHeader>);

struct XattrValHeader {
  std::uint16_t name_len{0};
  std::uint16_t value_len{0};
  std::uint32_t flags{0};
  std::uint64_t reserved{0};
};
static_assert(sizeof(XattrValHeader) == 16);
static_assert(std::is_trivially_copyable_v<XattrValHeader>);
static_assert(std::has_unique_object_representations_v<XattrValHeader>);

struct AclEntry {
  AclTag tag{AclTag::Everyone};
  AclType type{AclType::Allow};
  std::uint16_t flags{0};
  AclPerm perms{0};
  std::uint32_t principal_id{0};
  std::uint32_t reserved{0};
};
static_assert(sizeof(AclEntry) == 16);
static_assert(std::is_trivially_copyable_v<AclEntry>);
static_assert(std::has_unique_object_representations_v<AclEntry>);

struct AclValHeader {
  std::uint16_t entry_count{0};
  std::uint16_t version{1};
  std::uint32_t reserved{0};
};
static_assert(sizeof(AclValHeader) == 8);
static_assert(std::is_trivially_copyable_v<AclValHeader>);
static_assert(std::has_unique_object_representations_v<AclValHeader>);

struct RefcountVal {
  std::uint64_t physical_lba{0};
  std::uint32_t block_count{0};
  std::uint32_t refcount{1};
};
static_assert(sizeof(RefcountVal) == 16);
static_assert(std::is_trivially_copyable_v<RefcountVal>);
static_assert(std::has_unique_object_representations_v<RefcountVal>);

struct SnapshotVal {
  std::uint32_t snap_id{0};
  std::uint32_t parent_snap_id{0};
  std::uint64_t created_gen{0};
  std::uint64_t created_extent_gen{0};
  std::uint64_t created_ns{0};
  std::uint32_t flags{0};
  std::uint32_t name_len{0};
  TreePtr main_root{};
  std::array<char, MAX_SNAPSHOT_NAME_LEN> name{};

  [[nodiscard]] constexpr std::string_view name_view() const noexcept {
    std::size_t n = name_len < MAX_SNAPSHOT_NAME_LEN ? name_len : MAX_SNAPSHOT_NAME_LEN;
    return {name.data(), n};
  }
};
static_assert(sizeof(SnapshotVal) == 160);
static_assert(std::is_trivially_copyable_v<SnapshotVal>);
static_assert(std::has_unique_object_representations_v<SnapshotVal>);

[[nodiscard]] constexpr std::array<std::uint64_t, 3> superblock_slot_lbas(
    std::uint64_t total_blocks) noexcept {
  std::uint64_t slot0 = SB_SLOT0_LBA;
  if (total_blocks < MIN_VOLUME_BLOCKS) {
    return {slot0, slot0, slot0};
  }

  std::uint64_t slot1 = total_blocks / 2;
  std::uint64_t slot2 = total_blocks - SB_SLOT0_LBA;
  return {slot0, slot1, slot2};
}

[[nodiscard]] constexpr bool is_superblock_lba(std::uint64_t lba,
                                               std::uint64_t total_blocks) noexcept {
  auto slots = superblock_slot_lbas(total_blocks);
  return lba == slots[0] || lba == slots[1] || lba == slots[2];
}

[[nodiscard]] constexpr std::uint32_t default_wal_ring_blocks(std::uint64_t total_blocks) noexcept {
  std::uint64_t scaled = total_blocks / 64;
  if (scaled < 8) {
    return 8;
  }

  if (scaled > 256) {
    return 256;
  }

  return static_cast<std::uint32_t>(scaled);
}

[[nodiscard]] constexpr std::uint64_t first_data_lba(std::uint64_t wal_ring_start_lba,
                                                     std::uint32_t wal_ring_blocks) noexcept {
  return wal_ring_start_lba + wal_ring_blocks;
}

[[nodiscard]] inline std::uint64_t dir_name_hash(const std::array<std::uint64_t, 2>& seed,
                                                 std::string_view name) noexcept {
  auto bytes = std::as_bytes(std::span{name.data(), name.size()});
  return ulib::crypto::SipHash24::hash64(seed[0], seed[1], bytes);
}

[[nodiscard]] inline Checksum256 compute_superblock_checksum(const SuperBlock& sb) noexcept {
  auto bytes = std::as_bytes(std::span{&sb, 1}).first(offsetof(SuperBlock, sb_checksum));
  return ulib::crypto::Blake3::hash<32>(bytes);
}

[[nodiscard]] inline bool verify_superblock_checksum(const SuperBlock& sb) noexcept {
  if (sb.magic != SUPERBLOCK_MAGIC || sb.version != FORMAT_VERSION ||
      sb.sector_size != BLOCK_SIZE || sb.node_size_bytes != BLOCK_SIZE ||
      sb.default_csum_algo != CsumAlgo::Blake3) {
    return false;
  }

  return compute_superblock_checksum(sb) == sb.sb_checksum;
}

[[nodiscard]] inline Checksum128 compute_wal_epoch_seed(const Uuid& uuid,
                                                        std::uint64_t generation) noexcept {
  std::array<std::byte, sizeof(Uuid) + sizeof(std::uint64_t)> buf{};
  std::memcpy(buf.data(), uuid.data(), uuid.size());
  ulib::endian::store_le64(std::span{buf}.subspan(uuid.size()).first<8>(), generation);
  return ulib::crypto::Blake3::hash<16>(buf);
}

[[nodiscard]] inline Checksum128 compute_wal_frame_checksum(
    const WalFrameHeader& hdr, std::span<const std::byte> payload) noexcept {
  ulib::crypto::Blake3 h{};
  h.update(std::as_bytes(std::span{&hdr, 1}).first(offsetof(WalFrameHeader, frame_checksum)));
  if (!payload.empty()) {
    h.update(payload);
  }

  Checksum128 out{};
  h.finalize(out);
  return out;
}

[[nodiscard]] inline Checksum128 compute_wal_shard_seed(const Uuid& uuid, std::uint64_t generation,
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

// Stored under RecordType::Policy at (ino, VERITY_POLICY_OFFSET).
struct FsVerityDescriptor {
  std::uint32_t version{FSVERITY_VERSION};
  std::uint32_t block_size{FSVERITY_BLOCK_SIZE};
  std::uint64_t file_size{0};
  CsumAlgo hash_algo{CsumAlgo::Blake3};
  std::uint16_t reserved0{0};
  std::uint32_t reserved1{0};
  Checksum256 root_hash{};  // 256-bit BLAKE3 Merkle root over 4 KiB plaintext leaves
};
static_assert(sizeof(FsVerityDescriptor) == 56);
static_assert(std::is_trivially_copyable_v<FsVerityDescriptor>);
static_assert(std::has_unique_object_representations_v<FsVerityDescriptor>);

[[nodiscard]] inline Checksum256 compute_fsverity_digest(const FsVerityDescriptor& desc) noexcept {
  return ulib::crypto::Blake3::hash_derive_key<32>("orbis v1 fsverity-digest",
                                                   std::as_bytes(std::span{&desc, 1}));
}

// Stored under RecordType::Policy at (ino, STORAGE_POLICY_OFFSET).
struct StoragePolicyVal {
  std::uint32_t version{1};
  PolicyFieldMask mask{PolicyFieldMask::None};
  WorkloadProfile profile{WorkloadProfile::DefaultBalanced};
  CompressionCodec compression{CompressionCodec::None};
  AllocStream preferred_stream{AllocStream::Warm};
  DeviceTier target_tier{DeviceTier::NvmeFast};
  RedundancyProfile redundancy{RedundancyProfile::Single};
  std::uint8_t dedup_opt_in{0};
  std::uint8_t strict_confidential{0};
  std::uint8_t reserved0{0};
  std::array<std::uint8_t, 16> reserved1{};
};
static_assert(sizeof(StoragePolicyVal) == 32);
static_assert(std::is_trivially_copyable_v<StoragePolicyVal>);
static_assert(std::has_unique_object_representations_v<StoragePolicyVal>);

// Stored under RecordType::Quota at (quota_id, 0).
struct QuotaVal {
  std::uint64_t soft_limit_bytes{0};  // 0 = unlimited
  std::uint64_t hard_limit_bytes{0};  // 0 = unlimited
  std::uint64_t exclusive_bytes{0};   // refcount == 1
  std::uint64_t shared_bytes{0};      // refcount > 1 (reflink / snapshot)
  std::uint64_t inode_limit{0};       // 0 = unlimited
  std::uint64_t inode_count{0};
};
static_assert(sizeof(QuotaVal) == 48);
static_assert(std::is_trivially_copyable_v<QuotaVal>);
static_assert(std::has_unique_object_representations_v<QuotaVal>);

// Stored under RecordType::DedupHint at (DEDUP_OBJECT_ID, hash_prefix, disambiguator).
struct DedupHintVal {
  std::uint64_t physical_lba{0};
  std::uint32_t physical_len{0};
  std::uint32_t logical_len{0};
  std::uint64_t generation{0};
  std::uint16_t device_id{0};
  std::uint8_t tier_and_profile{0};
  std::uint8_t codec_and_crypto{0};
  std::uint32_t reserved{0};
  Checksum128 content_hash{};
};
static_assert(sizeof(DedupHintVal) == 48);
static_assert(std::is_trivially_copyable_v<DedupHintVal>);
static_assert(std::has_unique_object_representations_v<DedupHintVal>);

// Stored in SuperBlock::device_table_ptr under RecordType::DeviceDesc at (DEVICE_TABLE_OBJECT_ID,
// device_id).
struct DeviceDescriptor {
  std::uint16_t device_id{0};
  DeviceTier tier{DeviceTier::NvmeFast};
  DeviceState state{DeviceState::Online};
  DeviceCapFlags caps{DeviceCapFlags::None};
  std::uint64_t total_blocks{0};
  std::uint64_t allocated_blocks{0};
  std::uint32_t sector_size{BLOCK_SIZE};
  std::uint32_t zone_blocks{0};
  std::uint16_t fdp_ruh_hot{0};
  std::uint16_t fdp_ruh_warm{1};
  std::uint16_t fdp_ruh_cold{2};
  std::uint16_t reserved0{0};
  Uuid dev_uuid{};
  std::array<std::uint8_t, 8> reserved1{};
};
static_assert(sizeof(DeviceDescriptor) == 64);
static_assert(std::is_trivially_copyable_v<DeviceDescriptor>);
static_assert(std::has_unique_object_representations_v<DeviceDescriptor>);

[[nodiscard]] constexpr std::uint32_t redundancy_physical_blocks(
    std::uint32_t data_blocks, RedundancyProfile profile) noexcept {
  switch (profile) {
    case RedundancyProfile::Mirror2:
      return data_blocks * 2;
    case RedundancyProfile::Mirror3:
      return data_blocks * 3;
    case RedundancyProfile::EcRs:
      return data_blocks + 1;  // N data blocks + 1 XOR parity block
    case RedundancyProfile::Single:
    case RedundancyProfile::DupMeta:
      return data_blocks;
  }

  return data_blocks;
}

[[nodiscard]] constexpr std::uint32_t extent_stored_blocks(const ExtentPtr& ext) noexcept {
  if (ext.physical_len == 0 || (ext.physical_len % BLOCK_SIZE) != 0) {
    return 0;
  }

  return redundancy_physical_blocks(ext.physical_len / BLOCK_SIZE, extent_redundancy(ext));
}

struct RmapDiskEntry {
  std::uint64_t physical_lba{0};
  std::uint64_t object_id{0};
  std::uint64_t logical_offset{0};
  std::uint32_t block_count{0};
  std::uint16_t disambiguator{0};
  std::uint16_t device_id{0};
};
static_assert(sizeof(RmapDiskEntry) == 32);
static_assert(std::is_trivially_copyable_v<RmapDiskEntry>);
static_assert(std::has_unique_object_representations_v<RmapDiskEntry>);

// Optional cross-device replica stripe descriptor appended after ExtentPtr when a
// Mirror2 / Mirror3 / EcRs extent places extra stripes on distinct online pool devices.
struct StripeReplica {
  std::uint16_t device_id{0};
  std::uint16_t reserved0{0};
  std::uint32_t reserved1{0};
  std::uint64_t physical_lba{0};
};
static_assert(sizeof(StripeReplica) == 16);
static_assert(std::is_trivially_copyable_v<StripeReplica>);
static_assert(std::has_unique_object_representations_v<StripeReplica>);

inline constexpr std::size_t MAX_EXTENT_REPLICAS = 2;
inline constexpr std::size_t MAX_EXTENT_RECORD_BYTES =
    sizeof(ExtentPtr) + MAX_EXTENT_REPLICAS * sizeof(StripeReplica);
static_assert(MAX_EXTENT_RECORD_BYTES == 80);

struct DecodedExtent {
  ExtentPtr ext{};
  std::uint8_t replica_count{0};
  std::array<StripeReplica, MAX_EXTENT_REPLICAS> replicas{};

  [[nodiscard]] constexpr bool is_cross_device() const noexcept { return replica_count > 0; }

  [[nodiscard]] constexpr std::uint32_t data_blocks() const noexcept {
    return (ext.physical_len > 0 && (ext.physical_len % BLOCK_SIZE) == 0)
               ? (ext.physical_len / BLOCK_SIZE)
               : 0;
  }

  [[nodiscard]] constexpr std::uint32_t primary_stored_blocks() const noexcept {
    return is_cross_device() ? data_blocks() : extent_stored_blocks(ext);
  }

  [[nodiscard]] constexpr std::uint32_t replica_stored_blocks() const noexcept {
    return extent_redundancy(ext) == RedundancyProfile::EcRs ? 1u : data_blocks();
  }

  [[nodiscard]] constexpr std::size_t encoded_size() const noexcept {
    return sizeof(ExtentPtr) + static_cast<std::size_t>(replica_count) * sizeof(StripeReplica);
  }
};

[[nodiscard]] inline std::optional<DecodedExtent> decode_extent_payload(
    std::span<const std::byte> raw) noexcept {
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

[[nodiscard]] inline std::span<const std::byte> encode_extent_payload(
    const DecodedExtent& de, std::span<std::byte, MAX_EXTENT_RECORD_BYTES> buf) noexcept {
  std::memcpy(buf.data(), &de.ext, sizeof(ExtentPtr));
  std::size_t count = std::min<std::size_t>(de.replica_count, MAX_EXTENT_REPLICAS);
  for (std::size_t i = 0; i < count; ++i) {
    std::memcpy(buf.data() + sizeof(ExtentPtr) + i * sizeof(StripeReplica), &de.replicas[i],
                sizeof(StripeReplica));
  }

  return std::span<const std::byte>{buf.data(), sizeof(ExtentPtr) + count * sizeof(StripeReplica)};
}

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

[[nodiscard]] inline std::optional<std::uint8_t> find_extent_stripe_index(
    const DecodedExtent& de, std::uint16_t device_id, std::uint64_t lba) noexcept {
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

[[nodiscard]] inline bool extent_uses_device(const DecodedExtent& de,
                                             std::uint16_t device_id) noexcept {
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

inline void xor_block_inplace(std::span<std::byte, BLOCK_SIZE> dst,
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

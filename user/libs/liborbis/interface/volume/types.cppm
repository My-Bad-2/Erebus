export module erebus.orbis:volume_types;

import std;
import erebus.libc;
export import erebus.base;
export import :bplus_tree;
export import :concepts;
export import :format;
export import :format_ops;

export namespace orbis {
struct FormatOptions {
  std::string_view label{"orbis"};
  std::uint64_t segment_bytes{DEFAULT_SEGMENT_BYTES};
  std::uint32_t reserved_meta_percent{4};
  EncAlgo enc_algo{EncAlgo::None};
  CompressionCodec compression{CompressionCodec::None};
  VolumePolicyFlags policy_flags{VolumePolicyFlags::None};
  std::optional<VolumeKey> kek{};
  RedundancyProfile meta_redundancy{RedundancyProfile::Single};
};

struct DirEntryView {
  std::uint64_t ino{0};
  std::uint64_t dir_seq{0};
  FileType file_type{FileType::Unknown};
  std::string_view name{};
};

struct VolumeStats {
  std::uint64_t total_blocks{0};
  std::uint64_t free_blocks{0};
  std::uint64_t user_free_blocks{0};
  std::uint64_t reserved_blocks{0};
  std::uint64_t generation{0};
  bool read_only{false};
};

struct SnapshotView {
  std::uint32_t snap_id{0};
  std::uint32_t parent_snap_id{0};
  std::uint64_t created_gen{0};
  std::uint64_t created_extent_gen{0};
  std::uint64_t created_ns{0};
  std::uint32_t flags{0};
  std::string_view name{};
};

inline constexpr std::size_t WAL_STAGE_BYTES = BLOCK_SIZE;

template <PageCacheBackend Cache>
struct WalStaging {
  AlignedPage<Cache> buf{};
  std::size_t bytes{0};
  std::uint32_t count{0};
  bool overflowed{false};

  [[nodiscard]] bool init(Cache& cache) noexcept {
    if (!buf.valid()) {
      buf = AlignedPage<Cache>{cache, WAL_STAGE_BYTES};
    }

    reset();
    return buf.valid();
  }

  void reset() noexcept {
    bytes = 0;
    count = 0;
    overflowed = false;
  }

  void record_put(const Key& key, std::span<const std::byte> val) noexcept {
    if (overflowed || !buf.valid()) {
      overflowed = true;
      return;
    }

    std::size_t need = sizeof(WalRecordHeader) + val.size();
    if (val.size() > std::numeric_limits<std::uint16_t>::max() ||
        bytes > WAL_STAGE_BYTES - sizeof(WalFrameHeader) ||
        need > (WAL_STAGE_BYTES - sizeof(WalFrameHeader)) - bytes) {
      overflowed = true;
      return;
    }

    WalRecordHeader rh{};
    rh.key = key;
    rh.op = WalRecordOp::Put;
    rh.val_len = static_cast<std::uint16_t>(val.size());
    std::memcpy(buf.data() + bytes, &rh, sizeof(rh));
    if (!val.empty()) {
      std::memcpy(buf.data() + bytes + sizeof(rh), val.data(), val.size());
    }

    bytes += need;
    ++count;
  }

  void record_erase(const Key& key) noexcept {
    if (overflowed || !buf.valid()) {
      overflowed = true;
      return;
    }

    constexpr std::size_t need = sizeof(WalRecordHeader);
    if (bytes > WAL_STAGE_BYTES - sizeof(WalFrameHeader) ||
        need > (WAL_STAGE_BYTES - sizeof(WalFrameHeader)) - bytes) {
      overflowed = true;
      return;
    }

    WalRecordHeader rh{};
    rh.key = key;
    rh.op = WalRecordOp::Erase;
    std::memcpy(buf.data() + bytes, &rh, sizeof(rh));
    bytes += need;
    ++count;
  }
};

template <PageCacheBackend Cache>
struct WalShard {
  WalStaging<Cache> stage{};
  std::uint32_t start_slot{0};
  std::uint32_t slot_count{0};
  std::uint32_t write_cursor{0};
  Checksum128 last_hash{};
  std::uint64_t last_lsn{0};

  void reset_for_epoch(const Uuid& uuid, std::uint64_t gen, std::uint32_t shard_id) noexcept {
    write_cursor = 0;
    last_hash = compute_wal_shard_seed(uuid, gen, shard_id);
    last_lsn = 0;
    stage.reset();
  }
};

enum class SessionOpKind : std::uint8_t {
  CreateFile = 1,
  Mkdir = 2,
  Write = 3,
  Truncate = 4,
  Unlink = 5,
  Rmdir = 6,
  Rename = 7,
  Link = 8,
  SetXattr = 9,
  RemoveXattr = 10,
  Chmod = 11,
  Chown = 12,
  Utimens = 13,
};

struct SessionOpHeader {
  SessionOpKind kind{SessionOpKind::Write};
  std::uint8_t reserved0{0};
  std::uint16_t name1_len{0};
  std::uint16_t name2_len{0};
  std::uint16_t reserved1{0};
  std::uint32_t payload_len{0};
  std::uint32_t mode_or_uid{0};
  std::uint32_t gid{0};
  std::uint32_t reserved2{0};
  std::uint64_t arg0{0};
  std::uint64_t arg1{0};
  std::uint64_t arg2{0};
};

// Dynamically growing session transaction stage buffer backed by PageCacheBackend.
template <PageCacheBackend Cache>
struct SessionTxSlot {
  std::uint64_t owner_id{0};
  std::uint64_t tx_id{0};
  std::size_t capacity{0};
  std::size_t used_bytes{0};
  std::uint32_t op_count{0};
  AlignedPage<Cache> stage{};

  void reset() noexcept {
    owner_id = 0;
    tx_id = 0;
    capacity = 0;
    used_bytes = 0;
    op_count = 0;
    stage.reset();
  }

  [[nodiscard]] Result<void> ensure_capacity(Cache& cache, std::size_t need_total) noexcept {
    if (need_total <= capacity && stage.valid()) {
      return {};
    }

    std::size_t target = capacity == 0 ? BLOCK_SIZE : capacity;
    while (target < need_total) {
      if (target > std::numeric_limits<std::size_t>::max() / 2) {
        target = need_total;
        break;
      }

      target *= 2;
    }

    auto aligned = ulib::maths::align_up_checked<std::size_t>(target, BLOCK_SIZE);
    if (!aligned || *aligned == 0) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    AlignedPage<Cache> grown{cache, *aligned};
    if (!grown.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (used_bytes > 0 && stage.valid()) {
      std::memcpy(grown.data(), stage.data(), used_bytes);
    }

    stage = std::move(grown);
    capacity = *aligned;
    return {};
  }
};

struct DirtyThrottlePolicy {
  std::uint8_t soft_dirty_percent{50};  // Flush dirty CoW pages via BlockCache
  std::uint8_t hard_dirty_percent{75};  // Trigger full sync() when auto_checkpoint is true
  std::uint64_t max_epoch_age_ns{5'000'000'000};  // 5s dirty epoch age (auto_checkpoint = true)
  bool enabled{false};
  bool auto_checkpoint{false};  // Off by default for deterministic unit tests; enabled in server
};

struct WritebackStats {
  std::uint64_t dirty_since_ns{0};
  std::uint64_t throttled_flushes{0};
  std::uint64_t throttled_syncs{0};
  std::uint64_t pressure_reclaims{0};
};

struct PressureReclaimStats {
  std::size_t flushed_dirty_pages{0};
  std::size_t reclaimed_clean_pages{0};
  bool synced_epoch{false};
};

struct SegmentAllocStats {
  std::uint64_t effective_segment_blocks{0};
  std::array<std::uint64_t, ALLOC_STREAM_COUNT> stream_alloc_blocks{};
  std::array<std::uint64_t, ALLOC_STREAM_COUNT> stream_active_seg{};
  std::array<bool, ALLOC_STREAM_COUNT> stream_active{};
  std::uint64_t slab_opens{0};
  std::uint64_t slab_hits{0};
  std::uint64_t slab_evictions{0};
  std::uint64_t fallback_allocs{0};
};

struct RefcountKey {
  std::uint16_t device_id{0};
  std::uint16_t reserved0{0};
  std::uint32_t reserved1{0};
  std::uint64_t physical_lba{0};

  [[nodiscard]] constexpr std::strong_ordering operator<=>(const RefcountKey&) const noexcept =
      default;
};
static_assert(sizeof(RefcountKey) == 16);

// Composite RMAP key ordered by (device_id, physical_lba) first so per-device / per-segment range
// scans run in O(log N + live extents) and group all reflinked owners of a shared extent.
struct RmapKey {
  std::uint64_t physical_lba{0};
  std::uint64_t object_id{0};
  std::uint64_t logical_offset{0};
  std::uint16_t disambiguator{0};
  std::uint16_t device_id{0};
  std::uint32_t reserved1{0};

  [[nodiscard]] constexpr std::strong_ordering operator<=>(const RmapKey& rhs) const noexcept {
    if (auto c = device_id <=> rhs.device_id; c != 0) return c;
    if (auto c = physical_lba <=> rhs.physical_lba; c != 0) return c;
    if (auto c = object_id <=> rhs.object_id; c != 0) return c;
    if (auto c = logical_offset <=> rhs.logical_offset; c != 0) return c;
    return disambiguator <=> rhs.disambiguator;
  }

  [[nodiscard]] constexpr bool operator==(const RmapKey& rhs) const noexcept {
    return (*this <=> rhs) == 0;
  }
};
static_assert(sizeof(RmapKey) == 32);

struct GcOptions {
  std::uint32_t max_segments{1};
  std::uint32_t max_relocate_blocks{256};  // I/O QoS token budget per call
  std::uint8_t min_free_percent{25};       // Only pick segments with >= this % free
  bool relocate_metadata{true};
  bool checkpoint{true};
  std::uint16_t device_id{0};
};

struct GcStats {
  std::uint64_t segments_scanned{0};
  std::uint64_t segments_evacuated{0};
  std::uint64_t extents_relocated{0};
  std::uint64_t blocks_relocated{0};
  std::uint64_t metadata_nodes_relocated{0};
  bool budget_exhausted{false};
};

struct DeviceEvacuateStats {
  std::uint16_t device_id{0};
  std::uint64_t extents_relocated{0};
  std::uint64_t blocks_relocated{0};
  std::uint64_t remaining_extents{0};
  bool completed{false};
};

struct TierMigrateOptions {
  std::uint32_t max_extents{32};
  std::uint32_t max_blocks{256};
  bool checkpoint{true};
};

struct TierMigrateStats {
  std::uint64_t extents_scanned{0};
  std::uint64_t extents_promoted{0};
  std::uint64_t extents_demoted{0};
  std::uint64_t blocks_migrated{0};
};

struct ShrinkStats {
  std::uint64_t old_total_blocks{0};
  std::uint64_t new_total_blocks{0};
  std::uint64_t extents_relocated{0};
  std::uint64_t blocks_relocated{0};
  std::uint64_t metadata_nodes_relocated{0};
};

struct GrowStats {
  std::uint64_t old_total_blocks{0};
  std::uint64_t new_total_blocks{0};
  std::uint64_t blocks_added{0};
  std::uint64_t metadata_nodes_relocated{0};
  std::uint64_t extents_relocated{0};
};

struct DedupStats {
  std::uint64_t extents_scanned{0};
  std::uint64_t extents_deduped{0};
  std::uint64_t blocks_saved{0};
  std::uint64_t hints_recorded{0};
};

struct ScrubOptions {
  std::uint64_t max_extents{0};  // 0 = scrub all extents; > 0 caps per-call work (QoS budget)
  bool verify_data_checksums{true};
  bool verify_snapshots{true};
  bool bypass_cache{true};
};

struct ScrubStats {
  std::uint64_t metadata_nodes_checked{0};
  std::uint64_t extents_checked{0};
  std::uint64_t encrypted_extents_checked{0};
  std::uint64_t encrypted_extents_skipped_locked{0};
  std::uint64_t checksum_errors{0};
  std::uint64_t metadata_self_heals{0};
  std::uint64_t data_self_heals{0};
};
}  // namespace orbis

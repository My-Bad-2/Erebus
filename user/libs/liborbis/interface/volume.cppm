export module erebus.orbis:volume;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.containers;
export import erebus.crypto;
export import :block_cache;
export import :bplus_tree;
export import :concepts;
export import :extent_map;
export import :format;
export import :volume_types;

export namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
class Volume {
  static constexpr std::size_t FREE_EXTENTS_PER_RECORD = 240;
  static constexpr std::size_t MAX_TYPED_VAL_BYTES = sizeof(ValHeader) + MAX_INLINE_DATA_BYTES;

  static_assert(FREE_EXTENTS_PER_RECORD * sizeof(FreeExtent) <=
                CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES);
  static_assert(sizeof(XattrValHeader) + MAX_XATTR_NAME_LEN + MAX_XATTR_VALUE_BYTES <=
                MAX_INLINE_DATA_BYTES);

  enum class AllocClass : std::uint8_t {
    User = 0,
    Reclaim = 1,
  };

  static_assert(WAL_SHARD_COUNT <= 32, "CausalDep::shard_mask requires WAL_SHARD_COUNT <= 32");

  struct CausalDep {
    std::uint32_t shard_mask{0};
    std::uint64_t lsn{0};
  };

  using RefcountMap =
      ulib::BPlusTree<std::uint64_t, RefcountVal, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using DirtyRefcountSet =
      ulib::BPlusTree<std::uint64_t, std::uint8_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using CausalMap =
      ulib::BPlusTree<std::uint64_t, CausalDep, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using OpenRefMap =
      ulib::BPlusTree<std::uint64_t, std::uint32_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using SessionTxMap = ulib::BPlusTree<std::uint64_t, SessionTxSlot<Cache>*, 256,
                                       PageCacheAllocator<Cache>, ulib::NoLock>;

  struct TreeAllocator {
    Volume& vol;
    AllocClass cls{AllocClass::User};
    bool track_frees{true};
    // True for main_root (preserve nodes reachable from active snapshots).
    // False for alloc_root and snap_root (never snapshot-shared).
    bool snapshot_aware{true};

    [[nodiscard]] Result<std::uint64_t> alloc_block() noexcept { return vol.alloc_blocks(1, cls); }

    [[nodiscard]] Result<void> free_block(std::uint64_t lba, std::uint64_t gen) noexcept {
      if (track_frees) {
        return vol.free_blocks(lba, 1, gen, /*committed_data=*/false, snapshot_aware);
      }

      return {};
    }
  };

  struct WalShardBackup {
    std::size_t bytes{0};
    std::uint32_t count{0};
    bool overflowed{false};
    AlignedPage<Cache> data{};
  };

  struct TxSnapshot {
    SuperBlock sb{};
    bool dirty{false};
    std::uint64_t tx_id{0};
    bool refcounts_dirty{false};
    std::uint32_t next_snap_id{1};
    std::uint32_t active_snap_count{0};
    std::uint64_t max_snap_gen{0};
    std::uint64_t max_snap_extent_gen{0};
    ExtentMap<Cache> reusable_backup;
    ExtentMap<Cache> deferred_backup;
    RefcountMap refcounts_backup;
    DirtyRefcountSet dirty_refcounts_backup;
    std::array<WalShardBackup, WAL_SHARD_COUNT> wal_backups{};
    bool valid{false};

    explicit TxSnapshot(Cache& cache) noexcept
        : reusable_backup{cache},
          deferred_backup{cache},
          refcounts_backup{PageCacheAllocator<Cache>{cache}},
          dirty_refcounts_backup{PageCacheAllocator<Cache>{cache}} {}
  };

  // Rolls back superblock, free-extent maps, refcounts, snapshot watermarks, cache dirty slots,
  // and all dirty WAL shards on error. Nested guards share the outer transaction's cache tx_id.
  class TxGuard {
    Volume& m_vol;
    TxSnapshot m_snap;
    bool m_committed{false};

   public:
    explicit TxGuard(Volume& vol) noexcept : m_vol{vol}, m_snap{vol.m_cache} {}

    [[nodiscard]] Result<void> begin() noexcept {
      m_snap.sb = m_vol.m_sb;
      m_snap.dirty = m_vol.m_dirty;
      m_snap.refcounts_dirty = m_vol.m_refcounts_dirty;
      m_snap.next_snap_id = m_vol.m_next_snap_id;
      m_snap.active_snap_count = m_vol.m_active_snap_count;
      m_snap.max_snap_gen = m_vol.m_max_snap_gen;
      m_snap.max_snap_extent_gen = m_vol.m_max_snap_extent_gen;

      if (auto r = m_snap.reusable_backup.clone_from(m_vol.m_reusable_frees); !r) {
        return r;
      }

      if (auto r = m_snap.deferred_backup.clone_from(m_vol.m_deferred_frees); !r) {
        return r;
      }

      if (!m_vol.m_refcounts.empty()) {
        bool ok = true;
        m_vol.m_refcounts.range(0, std::numeric_limits<std::uint64_t>::max(),
                                [&](const std::uint64_t& k, const RefcountVal& v) noexcept {
                                  if (!m_snap.refcounts_backup.insert(k, v)) {
                                    ok = false;
                                    return false;
                                  }

                                  return true;
                                });
        if (!ok) {
          return std::unexpected(FsError::OutOfMemory);
        }
      }

      if (!m_vol.m_dirty_refcounts.empty()) {
        bool ok = true;
        m_vol.m_dirty_refcounts.range(0, std::numeric_limits<std::uint64_t>::max(),
                                      [&](const std::uint64_t& k, std::uint8_t v) noexcept {
                                        if (!m_snap.dirty_refcounts_backup.insert(k, v)) {
                                          ok = false;
                                          return false;
                                        }

                                        return true;
                                      });
        if (!ok) {
          return std::unexpected(FsError::OutOfMemory);
        }
      }

      for (std::uint32_t s = 0; s < m_vol.m_active_wal_shards; ++s) {
        const WalStaging<Cache>& stage = m_vol.m_wal_shards[s].stage;
        WalShardBackup& bk = m_snap.wal_backups[s];
        bk.bytes = stage.bytes;
        bk.count = stage.count;
        bk.overflowed = stage.overflowed;
        if (stage.bytes > 0) {
          bk.data = AlignedPage<Cache>{m_vol.m_cache, WAL_STAGE_BYTES};
          if (!bk.data.valid()) {
            return std::unexpected(FsError::OutOfMemory);
          }

          std::memcpy(bk.data.data(), stage.buf.data(), stage.bytes);
        }
      }

      if (m_vol.m_tx_depth == 0) {
        m_vol.m_tx_allocs.reset();
        m_vol.m_tx_frees.reset();
        m_snap.tx_id = m_vol.m_block_cache.begin_tx();
      } else {
        m_snap.tx_id = 0;
      }

      ++m_vol.m_tx_depth;
      m_snap.valid = true;
      return {};
    }

    [[nodiscard]] Result<void> commit() noexcept {
      if (m_vol.m_tx_depth == 1) {
        if (m_vol.m_tx_frees.total_blocks() > 0) {
          if (auto r = m_vol.m_reusable_frees.merge_from(m_vol.m_tx_frees); !r) {
            return r;
          }

          m_vol.m_tx_frees.for_each(
              [this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
                m_vol.m_block_cache.invalidate(lba, count);
                return true;
              });
          m_vol.m_tx_frees.reset();
        }

        m_vol.m_tx_allocs.reset();
        m_vol.m_block_cache.commit_tx(m_snap.tx_id);
      }

      if (m_vol.m_tx_depth > 0) {
        --m_vol.m_tx_depth;
      }

      m_committed = true;
      return {};
    }

    ~TxGuard() noexcept {
      if (!m_snap.valid || m_committed) {
        return;
      }

      if (m_snap.tx_id != 0) {
        m_vol.m_block_cache.abort_tx(m_snap.tx_id);
      }

      m_vol.m_sb = m_snap.sb;
      m_vol.m_dirty = m_snap.dirty;
      m_vol.m_refcounts_dirty = m_snap.refcounts_dirty;
      m_vol.m_next_snap_id = m_snap.next_snap_id;
      m_vol.m_active_snap_count = m_snap.active_snap_count;
      m_vol.m_max_snap_gen = m_snap.max_snap_gen;
      m_vol.m_max_snap_extent_gen = m_snap.max_snap_extent_gen;
      m_vol.m_reusable_frees = std::move(m_snap.reusable_backup);
      m_vol.m_deferred_frees = std::move(m_snap.deferred_backup);
      m_vol.m_refcounts = std::move(m_snap.refcounts_backup);
      m_vol.m_dirty_refcounts = std::move(m_snap.dirty_refcounts_backup);

      for (std::uint32_t s = 0; s < m_vol.m_active_wal_shards; ++s) {
        WalStaging<Cache>& stage = m_vol.m_wal_shards[s].stage;
        const WalShardBackup& bk = m_snap.wal_backups[s];
        stage.bytes = bk.bytes;
        stage.count = bk.count;
        stage.overflowed = bk.overflowed;
        if (bk.bytes > 0 && bk.data.valid()) {
          std::memcpy(stage.buf.data(), bk.data.data(), bk.bytes);
        }
      }

      if (m_vol.m_tx_depth > 0) {
        --m_vol.m_tx_depth;
      }

      if (m_vol.m_tx_depth == 0) {
        m_vol.m_tx_allocs.reset();
        m_vol.m_tx_frees.reset();
      }
    }
  };

  // Temporarily switches main_root to a snapshot root and forces read-only mode.
  class ScopedRootGuard {
    Volume& m_vol;
    TreePtr m_saved_root{};
    bool m_saved_ro{false};

   public:
    ScopedRootGuard(Volume& vol, const TreePtr& snap_root) noexcept
        : m_vol{vol}, m_saved_root{vol.m_sb.main_root}, m_saved_ro{vol.m_read_only} {
      m_vol.m_sb.main_root = snap_root;
      m_vol.m_read_only = true;
    }

    ~ScopedRootGuard() noexcept {
      m_vol.m_sb.main_root = m_saved_root;
      m_vol.m_read_only = m_saved_ro;
    }

    ScopedRootGuard(const ScopedRootGuard&) = delete;
    ScopedRootGuard& operator=(const ScopedRootGuard&) = delete;
  };

  struct ResolvedDirEnt {
    DirEntValHeader hdr{};
    std::uint64_t name_hash{0};
    std::uint16_t disambiguator{0};
  };

  struct CoveringExtent {
    Key key{};
    ExtentPtr ptr{};
    ValFlags flags{ValFlags::None};
    std::uint64_t start_off{0};
    std::uint64_t end_off{0};
  };

  Dev& m_dev;
  Cache& m_cache;
  Rt& m_rt;
  BlockCache<Dev, Cache> m_block_cache;
  CowBTree<Dev, Cache> m_tree;
  SuperBlock m_sb{};
  std::uint64_t m_total_blocks{0};
  std::uint64_t m_reserved_blocks{0};
  std::uint64_t m_next_lsn{0};

  // Free-space & open-handle tracking
  ExtentMap<Cache> m_reusable_frees;
  ExtentMap<Cache> m_deferred_frees;
  ExtentMap<Cache> m_tx_frees;
  ExtentMap<Cache> m_tx_allocs;
  OpenRefMap m_open_refs;

  // Multi-shard causal WAL
  std::array<WalShard<Cache>, WAL_SHARD_COUNT> m_wal_shards{};
  std::uint32_t m_active_wal_shards{1};
  std::uint32_t m_current_wal_shard{0};
  CausalMap m_inode_causal;

  // Delayed extent refcounts & O(1) snapshots
  RefcountMap m_refcounts;
  DirtyRefcountSet m_dirty_refcounts;
  std::uint32_t m_next_snap_id{1};
  std::uint32_t m_active_snap_count{0};
  std::uint64_t m_max_snap_gen{0};
  std::uint64_t m_max_snap_extent_gen{0};
  bool m_refcounts_dirty{false};

  // Session-scoped atomic transactions (unbounded)
  std::uint64_t m_next_session_tx_id{1};
  SessionTxMap m_session_txs;

  // Volume state flags
  std::uint32_t m_tx_depth{0};
  bool m_mounted{false};
  bool m_read_only{false};
  bool m_dirty{false};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    std::uint32_t sec_sz = m_dev.sector_size();
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return BLOCK_SIZE / sec_sz;
  }

  [[nodiscard]] Result<void> read_blocks(std::uint64_t block_lba, std::uint32_t block_count,
                                         std::span<std::byte> out) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto end_blk = ulib::maths::checked_add(block_lba, std::uint64_t{block_count});
    auto byte_len = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
    auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    auto sector_count = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{*spb});
    if (!end_blk || *end_blk > m_total_blocks || !byte_len || *byte_len > out.size() ||
        !sector_lba || !sector_count || *sector_count > std::numeric_limits<std::uint32_t>::max())
        [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_dev.read_sectors(*sector_lba, static_cast<std::uint32_t>(*sector_count),
                              out.first(static_cast<std::size_t>(*byte_len)));
  }

  [[nodiscard]] Result<void> write_blocks(std::uint64_t block_lba, std::uint32_t block_count,
                                          std::span<const std::byte> in,
                                          bool fua = false) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto end_blk = ulib::maths::checked_add(block_lba, std::uint64_t{block_count});
    auto byte_len = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
    auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    auto sector_count = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{*spb});
    if (!end_blk || *end_blk > m_total_blocks || !byte_len || *byte_len > in.size() ||
        !sector_lba || !sector_count || *sector_count > std::numeric_limits<std::uint32_t>::max())
        [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    if (block_count == 1) {
      return m_block_cache.write_block(block_lba, in.first(BLOCK_SIZE), fua);
    }

    auto r = m_dev.write_sectors(*sector_lba, static_cast<std::uint32_t>(*sector_count),
                                 in.first(static_cast<std::size_t>(*byte_len)), fua);
    if (!r) {
      return r;
    }

    m_block_cache.invalidate(block_lba, block_count);
    return {};
  }

  [[nodiscard]] Result<void> read_block_direct(std::uint64_t block_lba,
                                               std::span<std::byte> out) noexcept {
    if (block_lba >= m_total_blocks) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_block_cache.read_direct(block_lba, out);
  }

  [[nodiscard]] Result<void> read_block(std::uint64_t block_lba,
                                        std::span<std::byte> out) noexcept {
    if (block_lba >= m_total_blocks || out.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    auto pinned = m_block_cache.get_or_read(block_lba);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    std::memcpy(out.data(), pinned->data(), BLOCK_SIZE);
    return {};
  }

  [[nodiscard]] Result<void> write_block(std::uint64_t block_lba, std::span<const std::byte> in,
                                         bool fua = false) noexcept {
    if (block_lba >= m_total_blocks) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_block_cache.write_block(block_lba, in, fua);
  }

  void discard_range_best_effort(std::uint64_t block_lba, std::uint64_t block_count) noexcept {
    auto spb = sectors_per_block();
    if (!spb || block_count == 0) {
      return;
    }

    auto sec_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    auto sec_cnt = ulib::maths::checked_mul(block_count, std::uint64_t{*spb});
    if (!sec_lba || !sec_cnt || *sec_cnt > std::numeric_limits<std::uint32_t>::max()) {
      return;
    }

    (void)m_dev.discard(*sec_lba, static_cast<std::uint32_t>(*sec_cnt));
  }

  [[nodiscard]] std::uint64_t compute_reserved_blocks(std::uint64_t total_blocks,
                                                      std::uint32_t percent) const noexcept {
    auto slots = superblock_slot_lbas(total_blocks);
    std::uint32_t wal_blocks = default_wal_ring_blocks(total_blocks);
    std::uint64_t data_start = first_data_lba(SB_SLOT0_LBA + 1, wal_blocks);
    if (slots[2] <= data_start) {
      return 0;
    }

    std::uint64_t usable = slots[2] - data_start - (slots[1] >= data_start ? 1 : 0);
    std::uint32_t clamped_pct = std::clamp<std::uint32_t>(percent, 3, 5);
    std::uint64_t by_pct = (usable * clamped_pct) / 100;
    std::uint64_t max_reserve = usable / 10;
    return std::min(std::max<std::uint64_t>(8, by_pct), max_reserve);
  }

  [[nodiscard]] std::uint64_t bump_free_blocks() const noexcept {
    auto slots = superblock_slot_lbas(m_total_blocks);
    if (m_sb.next_alloc_lba >= slots[2]) {
      return 0;
    }

    std::uint64_t avail = slots[2] - m_sb.next_alloc_lba;
    if (m_sb.next_alloc_lba <= slots[1] && slots[1] < slots[2]) {
      --avail;
    }

    return avail;
  }

  [[nodiscard]] std::uint64_t available_alloc_blocks() const noexcept {
    return bump_free_blocks() + m_reusable_frees.total_blocks();
  }

  [[nodiscard]] std::uint64_t total_free_blocks() const noexcept {
    return available_alloc_blocks() + m_deferred_frees.total_blocks() + m_tx_frees.total_blocks();
  }

  [[nodiscard]] Result<std::uint64_t> alloc_blocks(std::uint64_t count,
                                                   AllocClass cls = AllocClass::User) noexcept {
    if (count == 0) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (cls == AllocClass::User) {
      std::uint64_t avail = available_alloc_blocks();
      if (avail < count || (avail - count) < m_reserved_blocks) {
        return std::unexpected(FsError::NoSpace);
      }
    }

    if (auto reused = m_reusable_frees.alloc_first_fit(count)) {
      if (m_tx_depth > 0) {
        (void)m_tx_allocs.insert(*reused, count);
      }

      return *reused;
    }

    auto slots = superblock_slot_lbas(m_total_blocks);
    std::uint64_t end_limit = slots[2];
    std::uint64_t cursor = m_sb.next_alloc_lba;

    while (true) {
      auto end = ulib::maths::checked_add(cursor, count);
      if (!end || *end > end_limit) {
        return std::unexpected(FsError::NoSpace);
      }

      if (cursor <= slots[1] && slots[1] < *end) {
        cursor = slots[1] + 1;
        continue;
      }

      m_sb.next_alloc_lba = *end;
      if (m_tx_depth > 0) {
        (void)m_tx_allocs.insert(cursor, count);
      }

      return cursor;
    }
  }

  [[nodiscard]] Result<void> free_blocks(std::uint64_t lba, std::uint64_t count, std::uint64_t gen,
                                         bool committed_data = false,
                                         bool snapshot_aware = true) noexcept {
    if (count == 0 || lba == 0) {
      return {};
    }

    // main_root nodes from epochs covered by an active snapshot stay owned until delete_snapshot().
    if (snapshot_aware && m_active_snap_count > 0 && gen <= m_max_snap_gen) {
      return {};
    }

    // Committed-epoch metadata nodes and data extents stay quarantined until next superblock
    // commit.
    if (committed_data || gen <= m_sb.generation) {
      return m_deferred_frees.insert(lba, count);
    }

    // Blocks allocated inside the current transaction are absent from the rollback snapshot and
    // recycle immediately (critical for unlink/truncate under the ENOSPC reserve).
    if (m_tx_depth > 0) {
      if (m_tx_allocs.contains(lba, count)) {
        if (auto r = m_tx_allocs.carve(lba, count); !r) {
          return m_tx_frees.insert(lba, count);
        }

        if (auto r = m_reusable_frees.insert(lba, count); !r) {
          return r;
        }

        m_block_cache.invalidate(lba, count);
        return {};
      }

      return m_tx_frees.insert(lba, count);
    }

    if (auto r = m_reusable_frees.insert(lba, count); !r) {
      return r;
    }

    m_block_cache.invalidate(lba, count);
    return {};
  }

  [[nodiscard]] Result<void> check_writable() const noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (m_read_only) {
      return std::unexpected(FsError::ReadOnlyVolume);
    }

    return {};
  }

  [[nodiscard]] static constexpr Key inode_key(std::uint64_t ino) noexcept {
    return Key{ino, 0, 0, 0, RecordType::Inode, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key inline_key(std::uint64_t ino) noexcept {
    return Key{ino, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key extent_key(std::uint64_t ino, std::uint64_t logical_off,
                                                std::uint16_t disambig = 0) noexcept {
    return Key{ino, logical_off, 0, disambig, RecordType::Extent, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key dirent_key(std::uint64_t dir_ino, std::uint64_t name_hash,
                                                std::uint16_t disambig) noexcept {
    return Key{dir_ino, name_hash, 0, disambig, RecordType::DirEnt, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key dirseq_key(std::uint64_t dir_ino, std::uint64_t seq) noexcept {
    return Key{dir_ino, seq, 0, 0, RecordType::DirSeq, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key free_extent_key(std::uint64_t chunk_idx) noexcept {
    return Key{ALLOC_FREE_OBJECT_ID, chunk_idx, 0, 0, RecordType::FreeExtent, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key orphan_key(std::uint64_t ino) noexcept {
    return Key{ORPHAN_OBJECT_ID, ino, 0, 0, RecordType::Orphan, KeyFlags::None};
  }

  [[nodiscard]] static Result<void> validate_name(std::string_view name) noexcept {
    if (name.size() > MAX_NAME_LEN) {
      return std::unexpected(FsError::NameTooLong);
    }

    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos ||
        name.find('\0') != std::string_view::npos) {
      return std::unexpected(FsError::InvalidArgument);
    }

    return {};
  }

  [[nodiscard]] Result<void> put_main_record(const Key& key, std::span<const std::byte> payload,
                                             std::uint64_t gen, AllocClass cls,
                                             ValFlags flags = ValFlags::None,
                                             bool stage_wal = true) noexcept {
    if (payload.size() > MAX_INLINE_DATA_BYTES) {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::array<std::byte, MAX_TYPED_VAL_BYTES> framed{};
    ValHeader vh{};
    vh.record_version = RECORD_VERSION;
    vh.val_flags = flags;
    vh.payload_len = static_cast<std::uint32_t>(payload.size());
    std::memcpy(framed.data(), &vh, sizeof(vh));
    if (!payload.empty()) {
      std::memcpy(framed.data() + sizeof(vh), payload.data(), payload.size());
    }

    auto slice = std::span{framed.data(), sizeof(vh) + payload.size()};
    TreeAllocator alloc{*this, cls, true, /*snapshot_aware=*/true};
    auto root = m_tree.put(m_sb.main_root, key, slice, gen, alloc);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (stage_wal) {
      std::uint32_t shard = m_current_wal_shard % m_active_wal_shards;
      m_wal_shards[shard].stage.record_put(key, slice);
      if (key.object_id == ROOT_INODE_ID || key.object_id >= FIRST_USER_INODE_ID) {
        record_inode_causal_dep(key.object_id);
      }
    }

    m_dirty = true;
    return {};
  }

  [[nodiscard]] Result<void> erase_main_record(const Key& key, std::uint64_t gen, AllocClass cls,
                                               bool stage_wal = true) noexcept {
    TreeAllocator alloc{*this, cls, true, /*snapshot_aware=*/true};
    auto root = m_tree.erase(m_sb.main_root, key, gen, alloc);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (stage_wal) {
      std::uint32_t shard = m_current_wal_shard % m_active_wal_shards;
      m_wal_shards[shard].stage.record_erase(key);
      if (key.object_id == ROOT_INODE_ID || key.object_id >= FIRST_USER_INODE_ID) {
        record_inode_causal_dep(key.object_id);
      }
    }

    m_dirty = true;
    return {};
  }

  [[nodiscard]] static Result<std::pair<ValHeader, std::span<const std::byte>>> decode_val(
      std::span<const std::byte> raw) noexcept {
    if (raw.size() < sizeof(ValHeader)) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    ValHeader vh{};
    std::memcpy(&vh, raw.data(), sizeof(vh));
    if (vh.record_version != RECORD_VERSION || sizeof(ValHeader) + vh.payload_len != raw.size())
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    return std::pair{vh, raw.subspan(sizeof(ValHeader), vh.payload_len)};
  }

  [[nodiscard]] Result<std::pair<ValHeader, std::size_t>> get_main_record(
      const Key& key, std::span<std::byte> out_payload) noexcept {
    std::array<std::byte, MAX_TYPED_VAL_BYTES> framed{};
    auto len = m_tree.get(m_sb.main_root, key, framed);
    if (!len) {
      return std::unexpected(len.error());
    }

    auto decoded = decode_val(std::span{framed.data(), *len});
    if (!decoded) {
      return std::unexpected(decoded.error());
    }

    if (decoded->second.size() > out_payload.size()) {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!decoded->second.empty()) {
      std::memcpy(out_payload.data(), decoded->second.data(), decoded->second.size());
    }

    return std::pair{decoded->first, decoded->second.size()};
  }

  [[nodiscard]] Result<InodeVal> read_inode(std::uint64_t ino) noexcept {
    std::array<std::byte, sizeof(InodeVal)> buf{};
    auto res = get_main_record(inode_key(ino), buf);
    if (!res) {
      return std::unexpected(res.error());
    }

    if (res->second != sizeof(InodeVal)) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    InodeVal out{};
    std::memcpy(&out, buf.data(), sizeof(out));
    if (out.object_id != ino) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    return out;
  }

  [[nodiscard]] Result<void> write_inode(const InodeVal& inode, std::uint64_t gen,
                                         AllocClass cls = AllocClass::User) noexcept {
    return put_main_record(inode_key(inode.object_id), std::as_bytes(std::span{&inode, 1}), gen,
                           cls);
  }

  [[nodiscard]] SessionTxSlot<Cache>* alloc_session_tx_slot() noexcept {
    std::byte* raw = m_cache.alloc_aligned(sizeof(SessionTxSlot<Cache>));
    if (raw == nullptr) [[unlikely]] {
      return nullptr;
    }

    return new (raw) SessionTxSlot<Cache>{};
  }

  void free_session_tx_slot(SessionTxSlot<Cache>* slot) noexcept {
    if (slot == nullptr) {
      return;
    }

    slot->reset();
    std::destroy_at(slot);
    m_cache.free_aligned(reinterpret_cast<std::byte*>(slot), sizeof(SessionTxSlot<Cache>));
  }

  void clear_session_txs() noexcept {
    while (true) {
      std::optional<std::pair<std::uint64_t, SessionTxSlot<Cache>*>> victim{};
      m_session_txs.range(0, std::numeric_limits<std::uint64_t>::max(),
                          [&](const std::uint64_t& k, SessionTxSlot<Cache>* slot) noexcept {
                            victim = std::pair{k, slot};
                            return false;
                          });
      if (!victim) {
        break;
      }

      (void)m_session_txs.erase(victim->first);
      free_session_tx_slot(victim->second);
    }
  }

  void configure_wal_shards() noexcept;
  [[nodiscard]] bool init_wal_shards() noexcept;
  void record_inode_causal_dep(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<TreePtr> build_alloc_tree(const ExtentMap<Cache>& persisted,
                                                 std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> load_alloc_tree() noexcept;
  [[nodiscard]] Result<bool> replay_wal_ring() noexcept;
  [[nodiscard]] Result<void> checkpoint_epoch_locked(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<bool> validate_superblock_geometry(const SuperBlock& sb) const noexcept;

  [[nodiscard]] Result<std::optional<CoveringExtent>> find_covering_extent(
      std::uint64_t ino, std::uint64_t logical_off) noexcept;
  [[nodiscard]] Result<std::uint16_t> next_extent_disambiguator(std::uint64_t ino,
                                                                std::uint64_t blk_off) noexcept;
  [[nodiscard]] Result<void> read_and_verify_extent_slice(const ExtentPtr& ext,
                                                          std::uint64_t rel_blk_idx,
                                                          std::size_t in_blk,
                                                          std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<void> read_and_verify_extent_block(const ExtentPtr& ext,
                                                          std::uint64_t rel_blk_idx,
                                                          std::span<std::byte> out_block) noexcept;
  [[nodiscard]] Result<void> promote_inline_to_extent(std::uint64_t ino, InodeVal& inode,
                                                      std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<void> erase_extents_in_range(std::uint64_t ino, std::uint64_t range_start,
                                                    std::uint64_t range_end, std::uint64_t gen,
                                                    AllocClass cls) noexcept;
  [[nodiscard]] Result<void> erase_all_extents(std::uint64_t ino, std::uint64_t gen,
                                               AllocClass cls) noexcept;
  [[nodiscard]] Result<void> compact_range(std::uint64_t ino, InodeVal& inode,
                                           std::uint64_t range_start, std::uint64_t range_end,
                                           std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<void> maybe_compact_base_extent(std::uint64_t ino, InodeVal& inode,
                                                       std::uint64_t base_start,
                                                       std::uint64_t base_end, const Key& base_key,
                                                       std::uint64_t gen, AllocClass cls) noexcept;

  [[nodiscard]] Result<ResolvedDirEnt> find_dirent(std::uint64_t dir_ino,
                                                   std::string_view name) noexcept;
  [[nodiscard]] Result<std::uint16_t> next_free_disambiguator(std::uint64_t dir_ino,
                                                              std::uint64_t name_hash) noexcept;
  [[nodiscard]] Result<void> insert_dirent(InodeVal& parent, std::string_view name,
                                           std::uint64_t target_ino, FileType type,
                                           std::uint64_t gen,
                                           AllocClass cls = AllocClass::User) noexcept;
  [[nodiscard]] Result<void> remove_dirent(InodeVal& parent, const ResolvedDirEnt& ent,
                                           std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<bool> is_dir_empty(std::uint64_t dir_ino) noexcept;
  [[nodiscard]] Result<bool> is_descendant(std::uint64_t candidate_ino,
                                           std::uint64_t ancestor_ino) noexcept;
  [[nodiscard]] Result<void> erase_inode_records_of_type(std::uint64_t ino, RecordType type,
                                                         std::uint64_t gen,
                                                         AllocClass cls) noexcept;
  [[nodiscard]] Result<void> reclaim_inode_data_and_record(const InodeVal& inode, std::uint64_t gen,
                                                           AllocClass cls) noexcept;
  [[nodiscard]] Result<void> release_unlinked_inode(InodeVal& target, std::uint64_t gen,
                                                    AllocClass cls) noexcept;
  [[nodiscard]] Result<void> release_unlinked_dir(InodeVal& target, std::uint64_t gen,
                                                  AllocClass cls) noexcept;
  [[nodiscard]] Result<std::size_t> reclaim_orphans() noexcept;

  [[nodiscard]] Result<void> inc_extent_refcount(std::uint64_t physical_lba,
                                                 std::uint32_t block_count) noexcept;
  [[nodiscard]] Result<void> free_extent_blocks(std::uint64_t physical_lba,
                                                std::uint64_t block_count,
                                                std::uint64_t ext_gen) noexcept;
  [[nodiscard]] Result<void> load_refcounts_and_snapshots() noexcept;
  [[nodiscard]] Result<void> flush_refcounts_to_tree(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> collect_tree_blocks(const TreePtr& root, ExtentMap<Cache>& live,
                                                 ExtentMap<Cache>* reclaim_out) noexcept;
  [[nodiscard]] SessionTxSlot<Cache>* find_session_tx(std::uint64_t owner_id,
                                                      std::uint64_t tx_id) noexcept;
  [[nodiscard]] Result<void> append_session_op(SessionTxSlot<Cache>& slot,
                                               const SessionOpHeader& hdr,
                                               std::string_view name1 = {},
                                               std::string_view name2 = {},
                                               std::span<const std::byte> payload = {}) noexcept;

 public:
  Volume(Dev& dev, Cache& cache, Rt& rt,
         std::size_t cache_pages = DEFAULT_BLOCK_CACHE_PAGES) noexcept
      : m_dev{dev},
        m_cache{cache},
        m_rt{rt},
        m_block_cache{dev, cache, cache_pages},
        m_tree{dev, cache, m_block_cache},
        m_reusable_frees{cache},
        m_deferred_frees{cache},
        m_tx_frees{cache},
        m_tx_allocs{cache},
        m_open_refs{PageCacheAllocator<Cache>{cache}},
        m_inode_causal{PageCacheAllocator<Cache>{cache}},
        m_refcounts{PageCacheAllocator<Cache>{cache}},
        m_dirty_refcounts{PageCacheAllocator<Cache>{cache}},
        m_session_txs{PageCacheAllocator<Cache>{cache}} {}

  ~Volume() noexcept { clear_session_txs(); }

  Volume(const Volume&) = delete;
  Volume& operator=(const Volume&) = delete;

  [[nodiscard]] bool is_mounted() const noexcept { return m_mounted; }
  [[nodiscard]] bool is_read_only() const noexcept { return m_read_only; }
  [[nodiscard]] const SuperBlock& superblock() const noexcept { return m_sb; }
  [[nodiscard]] std::string_view label() const noexcept { return ulib::bounded_cstr(m_sb.label); }

  [[nodiscard]] static constexpr Key xattr_key(std::uint64_t ino, std::uint64_t name_hash,
                                               std::uint16_t disambig) noexcept {
    return Key{ino, name_hash, 0, disambig, RecordType::Xattr, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key acl_key(std::uint64_t ino) noexcept {
    return Key{ino, 0, 0, 0, RecordType::Acl, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key refcount_key(std::uint64_t physical_lba) noexcept {
    return Key{REFCOUNT_OBJECT_ID, physical_lba, 0, 0, RecordType::Refcount, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key snapshot_key(std::uint32_t snap_id) noexcept {
    return Key{SNAP_OBJECT_ID, snap_id, snap_id, 0, RecordType::Policy, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Result<void> check_mutable(const InodeVal& inode) noexcept {
    if (inode.is_immutable()) [[unlikely]] {
      return std::unexpected(FsError::Immutable);
    }

    return {};
  }

  [[nodiscard]] BlockCacheStats cache_stats() const noexcept { return m_block_cache.stats(); }
  void drop_caches() noexcept { m_block_cache.drop_caches(); }

  [[nodiscard]] std::uint32_t open_refcount(std::uint64_t ino) const noexcept {
    std::uint32_t refs = 0;
    (void)m_open_refs.get(ino, refs);
    return refs;
  }

  [[nodiscard]] Result<VolumeStats> statfs() const noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::uint64_t free_blks = total_free_blocks();
    std::uint64_t user_free = free_blks > m_reserved_blocks ? (free_blks - m_reserved_blocks) : 0;
    return VolumeStats{
        .total_blocks = m_total_blocks,
        .free_blocks = free_blks,
        .user_free_blocks = user_free,
        .reserved_blocks = m_reserved_blocks,
        .generation = m_sb.generation,
        .read_only = m_read_only,
    };
  }

  [[nodiscard]] Result<void> format(const FormatOptions& opts = {}) noexcept;
  [[nodiscard]] Result<void> mount() noexcept;
  [[nodiscard]] Result<void> fsync() noexcept;
  [[nodiscard]] Result<void> fsync_inode(std::uint64_t ino, std::uint32_t shard_id = 0) noexcept;
  [[nodiscard]] Result<void> flush_wal_shard(std::uint32_t shard_id) noexcept;
  void set_active_wal_shard(std::uint32_t shard_id) noexcept;
  [[nodiscard]] Result<void> sync() noexcept;
  [[nodiscard]] Result<void> fsck() noexcept;

  [[nodiscard]] Result<std::size_t> extent_count(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<std::size_t> compact_file(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<std::size_t> read(std::uint64_t ino, std::uint64_t offset,
                                         std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<std::size_t> write(std::uint64_t ino, std::uint64_t offset,
                                          std::span<const std::byte> data) noexcept;
  [[nodiscard]] Result<void> fallocate(std::uint64_t ino, std::uint64_t offset,
                                       std::uint64_t len) noexcept;
  [[nodiscard]] Result<void> truncate(std::uint64_t ino, std::uint64_t new_size) noexcept;

  [[nodiscard]] Result<void> open_inode(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<void> close_inode(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<InodeVal> stat(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<std::uint64_t> lookup(std::uint64_t dir_ino, std::string_view name) noexcept;
  [[nodiscard]] Result<std::uint64_t> create_file(std::uint64_t dir_ino, std::string_view name,
                                                  std::uint32_t perms = 0644u) noexcept;
  [[nodiscard]] Result<std::uint64_t> mkdir(std::uint64_t dir_ino, std::string_view name,
                                            std::uint32_t perms = 0755u) noexcept;
  [[nodiscard]] Result<std::uint64_t> symlink(std::uint64_t dir_ino, std::string_view name,
                                              std::string_view target) noexcept;
  [[nodiscard]] Result<std::size_t> readlink(std::uint64_t ino, std::span<char> out) noexcept;
  template <typename Fn>
  [[nodiscard]] Result<void> readdir(std::uint64_t dir_ino, std::uint64_t start_seq,
                                     Fn&& visitor) noexcept;
  [[nodiscard]] Result<void> unlink(std::uint64_t dir_ino, std::string_view name) noexcept;
  [[nodiscard]] Result<void> rmdir(std::uint64_t dir_ino, std::string_view name) noexcept;
  [[nodiscard]] Result<void> rename(std::uint64_t old_dir_ino, std::string_view old_name,
                                    std::uint64_t new_dir_ino, std::string_view new_name) noexcept;
  [[nodiscard]] Result<void> set_flags(std::uint64_t ino, InodeFlags flags) noexcept;
  [[nodiscard]] Result<void> chmod(std::uint64_t ino, std::uint32_t mode) noexcept;
  [[nodiscard]] Result<void> chown(std::uint64_t ino, std::uint32_t uid,
                                   std::uint32_t gid) noexcept;
  [[nodiscard]] Result<void> utimens(std::uint64_t ino, std::uint64_t atime_ns,
                                     std::uint64_t mtime_ns) noexcept;
  [[nodiscard]] Result<void> link(std::uint64_t dir_ino, std::string_view name,
                                  std::uint64_t target_ino) noexcept;
  [[nodiscard]] Result<void> setxattr(std::uint64_t ino, std::string_view name,
                                      std::span<const std::byte> value) noexcept;
  [[nodiscard]] Result<std::size_t> getxattr(std::uint64_t ino, std::string_view name,
                                             std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<void> removexattr(std::uint64_t ino, std::string_view name) noexcept;
  template <typename Fn>
  [[nodiscard]] Result<void> listxattr(std::uint64_t ino, Fn&& visitor) noexcept;
  [[nodiscard]] Result<void> set_acl(std::uint64_t ino, std::span<const AclEntry> entries) noexcept;
  [[nodiscard]] Result<std::size_t> get_acl(std::uint64_t ino, std::span<AclEntry> out) noexcept;
  [[nodiscard]] Result<void> remove_acl(std::uint64_t ino) noexcept;

  [[nodiscard]] Result<std::uint32_t> create_snapshot(std::string_view name,
                                                      std::uint32_t parent_snap_id = 0) noexcept;
  [[nodiscard]] Result<void> delete_snapshot(std::uint32_t snap_id) noexcept;
  [[nodiscard]] Result<SnapshotVal> stat_snapshot(std::uint32_t snap_id) noexcept;
  template <typename Fn>
  [[nodiscard]] Result<void> list_snapshots(Fn&& visitor) noexcept;
  [[nodiscard]] Result<std::size_t> read_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                     std::uint64_t offset,
                                                     std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<InodeVal> stat_in_snapshot(std::uint32_t snap_id,
                                                  std::uint64_t ino) noexcept;
  [[nodiscard]] Result<std::uint64_t> lookup_in_snapshot(std::uint32_t snap_id,
                                                         std::uint64_t dir_ino,
                                                         std::string_view name) noexcept;
  template <typename Fn>
  [[nodiscard]] Result<void> readdir_in_snapshot(std::uint32_t snap_id, std::uint64_t dir_ino,
                                                 std::uint64_t start_seq, Fn&& visitor) noexcept;
  [[nodiscard]] Result<std::size_t> readlink_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                         std::span<char> out) noexcept;
  [[nodiscard]] Result<std::size_t> getxattr_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                         std::string_view name,
                                                         std::span<std::byte> out) noexcept;
  template <typename Fn>
  [[nodiscard]] Result<void> listxattr_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                   Fn&& visitor) noexcept;
  [[nodiscard]] Result<std::size_t> get_acl_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                        std::span<AclEntry> out) noexcept;
  [[nodiscard]] Result<void> reflink(std::uint64_t src_ino, std::uint64_t dst_ino) noexcept;
  [[nodiscard]] Result<std::uint64_t> tx_begin(std::uint64_t owner_id) noexcept;
  [[nodiscard]] Result<void> tx_stage_write(std::uint64_t owner_id, std::uint64_t tx_id,
                                            std::uint64_t ino, std::uint64_t offset,
                                            std::span<const std::byte> data) noexcept;
  [[nodiscard]] Result<void> tx_stage_rename(std::uint64_t owner_id, std::uint64_t tx_id,
                                             std::uint64_t old_dir, std::string_view old_name,
                                             std::uint64_t new_dir,
                                             std::string_view new_name) noexcept;
  [[nodiscard]] Result<void> tx_stage_unlink(std::uint64_t owner_id, std::uint64_t tx_id,
                                             std::uint64_t dir_ino, std::string_view name) noexcept;
  [[nodiscard]] Result<void> tx_abort(std::uint64_t owner_id, std::uint64_t tx_id) noexcept;
  std::size_t tx_rollback_owner(std::uint64_t owner_id) noexcept;
  [[nodiscard]] Result<void> tx_commit(std::uint64_t owner_id, std::uint64_t tx_id) noexcept;
};
}  // namespace orbis

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<typename Volume<Dev, Cache, Rt>::CoveringExtent>>
Volume<Dev, Cache, Rt>::find_covering_extent(std::uint64_t ino,
                                             std::uint64_t logical_off) noexcept {
  std::uint64_t scan_lo_off =
      logical_off >= MAX_EXTENT_BYTES ? (logical_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
  Key lo = extent_key(ino, scan_lo_off, 0);
  Key hi = extent_key(ino, logical_off, std::numeric_limits<std::uint16_t>::max());

  std::optional<CoveringExtent> best{};
  bool corrupt = false;
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key& k, std::span<const std::byte> raw) noexcept {
                               auto dec = decode_val(raw);
                               if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                 corrupt = true;
                                 return false;
                               }

                               ExtentPtr ext{};
                               std::memcpy(&ext, dec->second.data(), sizeof(ext));
                               if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                                   ext.logical_len > MAX_EXTENT_BYTES) {
                                 corrupt = true;
                                 return false;
                               }

                               std::uint64_t ext_start = k.offset_or_hash;
                               auto ext_end = ulib::maths::checked_add(ext_start, ext.logical_len);
                               if (!ext_end) {
                                 corrupt = true;
                                 return false;
                               }

                               if (ext_start <= logical_off && logical_off < *ext_end) {
                                 if (!best || ext.generation >= best->ptr.generation) {
                                   best = CoveringExtent{
                                       .key = k,
                                       .ptr = ext,
                                       .flags = dec->first.val_flags,
                                       .start_off = ext_start,
                                       .end_off = *ext_end,
                                   };
                                 }
                               }

                               return true;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (corrupt) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  return best;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint16_t> Volume<Dev, Cache, Rt>::next_extent_disambiguator(
    std::uint64_t ino, std::uint64_t blk_off) noexcept {
  Key lo = extent_key(ino, blk_off, 0);
  Key hi = extent_key(ino, blk_off, std::numeric_limits<std::uint16_t>::max());
  std::uint32_t candidate = 0;
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key& k, std::span<const std::byte>) noexcept {
                               if (k.disambiguator == candidate) {
                                 ++candidate;
                                 return true;
                               }

                               return false;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (candidate > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  return static_cast<std::uint16_t>(candidate);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_slice(
    const ExtentPtr& ext, std::uint64_t rel_blk_idx, std::size_t in_blk,
    std::span<std::byte> out) noexcept {
  std::uint32_t blocks = ext.physical_len / BLOCK_SIZE;
  if (blocks == 0 || blocks > MAX_EXTENT_BLOCKS || (ext.physical_len % BLOCK_SIZE) != 0 ||
      rel_blk_idx >= blocks || in_blk > BLOCK_SIZE || out.size() > BLOCK_SIZE - in_blk)
      [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (blocks == 1) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    if (ulib::crypto::Blake3::hash<16>(pinned->span()) != ext.checksum) [[unlikely]] {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    std::memcpy(out.data(), pinned->data() + in_blk, out.size());
    return {};
  }

  ulib::crypto::Blake3 hasher{};
  for (std::uint32_t b = 0; b < blocks; ++b) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba + b);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    hasher.update(pinned->span());
    if (b == rel_blk_idx) {
      std::memcpy(out.data(), pinned->data() + in_blk, out.size());
    }
  }

  Checksum128 digest{};
  hasher.finalize(digest);
  if (digest != ext.checksum) [[unlikely]] {
    std::memset(out.data(), 0, out.size());
    return std::unexpected(FsError::ChecksumMismatch);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_block(
    const ExtentPtr& ext, std::uint64_t rel_blk_idx, std::span<std::byte> out_block) noexcept {
  if (out_block.size() < BLOCK_SIZE) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_and_verify_extent_slice(ext, rel_blk_idx, 0, out_block.first(BLOCK_SIZE));
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::promote_inline_to_extent(std::uint64_t ino, InodeVal& inode,
                                                              std::uint64_t gen,
                                                              AllocClass cls) noexcept {
  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  page.zero();
  auto existing = get_main_record(inline_key(ino), page.span().first(MAX_INLINE_DATA_BYTES));
  if (!existing) {
    if (existing.error() == FsError::NotFound) {
      return {};
    }

    return std::unexpected(existing.error());
  }

  if (existing->second > inode.size) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  auto blk_lba = alloc_blocks(1, cls);
  if (!blk_lba) {
    return std::unexpected(blk_lba.error());
  }

  if (auto r = write_block(*blk_lba, page.span()); !r) {
    return r;
  }

  ExtentPtr ext{};
  ext.physical_len = BLOCK_SIZE;
  ext.physical_lba = *blk_lba;
  ext.logical_len = BLOCK_SIZE;
  ext.generation = m_sb.next_extent_gen++;
  ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

  if (auto r = put_main_record(extent_key(ino, 0, 0), std::as_bytes(std::span{&ext, 1}), gen, cls);
      !r) {
    return r;
  }

  if (auto r = erase_main_record(inline_key(ino), gen, cls); !r) {
    return r;
  }

  inode.blocks = 1;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_extents_in_range(std::uint64_t ino,
                                                            std::uint64_t range_start,
                                                            std::uint64_t range_end,
                                                            std::uint64_t gen,
                                                            AllocClass cls) noexcept {
  while (true) {
    std::optional<Key> to_erase{};
    ExtentPtr found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, range_start, 0);
    Key hi = extent_key(ino, range_end - 1, std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          if (k.offset_or_hash >= range_start && *ext_end <= range_end) {
            to_erase = k;
            found_flags = dec->first.val_flags;
            found_ext = ext;
            return false;
          }

          return true;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!to_erase) {
      return {};
    }

    if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
      return r;
    }

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
      if (auto r = free_extent_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                      found_ext.generation);
          !r) {
        return r;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_all_extents(std::uint64_t ino, std::uint64_t gen,
                                                       AllocClass cls) noexcept {
  while (true) {
    std::optional<Key> to_erase{};
    ExtentPtr found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, 0, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                      corrupt = true;
                                      return false;
                                    }

                                    to_erase = k;
                                    found_flags = dec->first.val_flags;
                                    std::memcpy(&found_ext, dec->second.data(), sizeof(found_ext));
                                    return false;
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!to_erase) {
      return {};
    }

    if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
      return r;
    }

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
      if (auto r = free_extent_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                      found_ext.generation);
          !r) {
        return r;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::compact_range(std::uint64_t ino, InodeVal& inode,
                                                   std::uint64_t range_start,
                                                   std::uint64_t range_end, std::uint64_t gen,
                                                   AllocClass cls) noexcept {
  if (range_start >= range_end || (range_start % BLOCK_SIZE) != 0 ||
      (range_end % BLOCK_SIZE) != 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::uint64_t range_bytes = range_end - range_start;
  std::uint32_t num_blks = static_cast<std::uint32_t>(range_bytes / BLOCK_SIZE);
  if (num_blks == 0 || num_blks > MAX_EXTENT_BLOCKS) {
    return std::unexpected(FsError::InvalidArgument);
  }

  AlignedPage<Cache> buf{m_cache, static_cast<std::size_t>(range_bytes)};
  if (!buf.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t newly_mapped = 0;
  for (std::uint32_t b = 0; b < num_blks; ++b) {
    std::uint64_t blk_off = range_start + static_cast<std::uint64_t>(b) * BLOCK_SIZE;
    auto dst = buf.span().subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (!*cov) {
      std::memset(dst.data(), 0, BLOCK_SIZE);
      ++newly_mapped;
      continue;
    }

    if (erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::memset(dst.data(), 0, BLOCK_SIZE);
      continue;
    }

    std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
    if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, dst); !r) {
      return r;
    }
  }

  auto new_lba = alloc_blocks(num_blks, cls);
  if (!new_lba) {
    return std::unexpected(new_lba.error());
  }

  if (auto r = write_blocks(*new_lba, num_blks, buf.span()); !r) {
    return r;
  }

  if (auto r = erase_extents_in_range(ino, range_start, range_end, gen, cls); !r) {
    return r;
  }

  auto disambig = next_extent_disambiguator(ino, range_start);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  ExtentPtr ext{};
  ext.physical_len = static_cast<std::uint32_t>(range_bytes);
  ext.physical_lba = *new_lba;
  ext.logical_len = range_bytes;
  ext.generation = m_sb.next_extent_gen++;
  ext.checksum = ulib::crypto::Blake3::hash<16>(buf.span());

  if (auto r = put_main_record(extent_key(ino, range_start, *disambig),
                               std::as_bytes(std::span{&ext, 1}), gen, cls);
      !r) {
    return r;
  }

  inode.blocks += newly_mapped;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::maybe_compact_base_extent(
    std::uint64_t ino, InodeVal& inode, std::uint64_t base_start, std::uint64_t base_end,
    const Key& base_key, std::uint64_t gen, AllocClass cls) noexcept {
  std::uint64_t base_blocks = (base_end - base_start) / BLOCK_SIZE;
  if (base_blocks <= 1) {
    return {};
  }

  std::uint64_t shadowed = 0;
  for (std::uint64_t blk_off = base_start; blk_off < base_end; blk_off += BLOCK_SIZE) {
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (*cov && !((*cov)->key == base_key)) {
      ++shadowed;
    }
  }

  if (shadowed * 4 > base_blocks) {
    return compact_range(ino, inode, base_start, base_end, gen, cls);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::extent_count(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::size_t count = 0;
  Key lo = extent_key(ino, 0, 0);
  Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max());
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key&, std::span<const std::byte>) noexcept {
                               ++count;
                               return true;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  return count;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::compact_file(std::uint64_t ino) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return std::unexpected(m.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (inode->blocks == 0) {
    return 0;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::size_t compacted = 0;

  std::uint64_t cursor = 0;
  while (true) {
    std::optional<CoveringExtent> candidate{};
    bool corrupt = false;
    Key lo = extent_key(ino, cursor, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          candidate = CoveringExtent{k, ext, dec->first.val_flags, k.offset_or_hash, *ext_end};
          return false;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!candidate) {
      break;
    }

    bool has_overlap = false;
    Key ov_lo = extent_key(ino, candidate->start_off, 0);
    Key ov_hi = extent_key(ino, candidate->end_off - 1, std::numeric_limits<std::uint16_t>::max());
    scan = m_tree.scan_range(m_sb.main_root, ov_lo, ov_hi,
                             [&](const Key& k, std::span<const std::byte>) noexcept {
                               if (!(k == candidate->key)) {
                                 has_overlap = true;
                                 return false;
                               }

                               return true;
                             });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (has_overlap) {
      if (auto r = compact_range(ino, *inode, candidate->start_off, candidate->end_off, gen,
                                 AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      ++compacted;
    }

    cursor = candidate->end_off;
  }

  cursor = 0;
  while (true) {
    std::optional<std::uint64_t> run_start{};
    std::uint64_t run_end = 0;
    std::size_t run_count = 0;
    bool corrupt = false;

    Key lo = extent_key(ino, cursor, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
            if (!run_start) {
              cursor = *ext_end;
              return true;
            }

            return false;
          }

          if (!run_start) {
            run_start = k.offset_or_hash;
            run_end = *ext_end;
            run_count = 1;
            return true;
          }

          if (k.offset_or_hash == run_end && (*ext_end - *run_start) <= MAX_EXTENT_BYTES) {
            run_end = *ext_end;
            ++run_count;
            return true;
          }

          return false;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!run_start) {
      break;
    }

    if (run_count >= 2) {
      if (auto r = compact_range(ino, *inode, *run_start, run_end, gen, AllocClass::User); !r) {
        return std::unexpected(r.error());
      }

      ++compacted;
    }

    cursor = run_end;
  }

  if (compacted > 0) {
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return std::unexpected(r.error());
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return compacted;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::read(std::uint64_t ino, std::uint64_t offset,
                                                 std::span<std::byte> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (offset >= inode->size || out.empty()) {
    return 0;
  }

  std::size_t to_read = std::min<std::uint64_t>(out.size(), inode->size - offset);

  if (inode->blocks == 0) {
    std::array<std::byte, MAX_INLINE_DATA_BYTES> inline_buf{};
    auto res = get_main_record(inline_key(ino), inline_buf);
    if (!res) {
      if (res.error() == FsError::NotFound) {
        std::memset(out.data(), 0, to_read);
        return to_read;
      }

      return std::unexpected(res.error());
    }

    if (res->second > inode->size) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (offset < res->second) {
      std::size_t copy_len = std::min(to_read, res->second - static_cast<std::size_t>(offset));
      std::memcpy(out.data(), inline_buf.data() + offset, copy_len);
      if (copy_len < to_read) {
        std::memset(out.data() + copy_len, 0, to_read - copy_len);
      }
    } else {
      std::memset(out.data(), 0, to_read);
    }

    return to_read;
  }

  std::size_t done = 0;
  while (done < to_read) {
    std::uint64_t cur_off = offset + done;
    std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
    std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
    std::size_t chunk = std::min<std::size_t>(to_read - done, BLOCK_SIZE - in_blk);

    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (!*cov || erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::memset(out.data() + done, 0, chunk);
      done += chunk;
      continue;
    }

    std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
    if (auto r =
            read_and_verify_extent_slice((*cov)->ptr, rel_blk, in_blk, out.subspan(done, chunk));
        !r) {
      return std::unexpected(r.error());
    }

    done += chunk;
  }

  return to_read;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::write(std::uint64_t ino, std::uint64_t offset,
                                                  std::span<const std::byte> data) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return std::unexpected(m.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (data.empty()) {
    return 0;
  }

  auto end_off = ulib::maths::checked_add(offset, std::uint64_t{data.size()});
  if (!end_off) {
    return std::unexpected(FsError::OutOfBounds);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t new_size = std::max(inode->size, *end_off);

  if (inode->blocks == 0 && new_size <= MAX_INLINE_DATA_BYTES) {
    std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
    auto existing = get_main_record(inline_key(ino), buf);
    if (!existing && existing.error() != FsError::NotFound) {
      return std::unexpected(existing.error());
    }

    if (existing && existing->second > inode->size) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    std::memcpy(buf.data() + offset, data.data(), data.size());

    if (auto r = put_main_record(inline_key(ino),
                                 std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                                 AllocClass::User);
        !r) {
      return std::unexpected(r.error());
    }

    inode->size = new_size;
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return data.size();
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  bool overwriting_all_blk0 = (offset == 0 && data.size() >= BLOCK_SIZE);
  if (inode->blocks == 0 && inode->size > 0) {
    if (overwriting_all_blk0) {
      if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::User);
          !r && r.error() != FsError::NotFound) {
        return std::unexpected(r.error());
      }
    } else if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return std::unexpected(r.error());
    }
  }

  std::size_t done = 0;
  while (done < data.size()) {
    std::uint64_t cur_off = offset + done;
    std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
    std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
    std::size_t remaining = data.size() - done;

    if (in_blk == 0 && remaining >= BLOCK_SIZE) {
      std::uint32_t run_blocks = std::min<std::size_t>(remaining / BLOCK_SIZE, MAX_EXTENT_BLOCKS);
      std::uint64_t run_bytes_total = static_cast<std::uint64_t>(run_blocks) * BLOCK_SIZE;
      std::uint64_t run_end = blk_off + run_bytes_total;

      bool can_batch = (run_blocks > 1);
      bool any_overlap = false;
      bool all_contained = true;
      if (can_batch) {
        std::uint64_t scan_lo =
            blk_off >= MAX_EXTENT_BYTES ? (blk_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
        Key lo = extent_key(ino, scan_lo, 0);
        Key hi = extent_key(ino, run_end - 1, std::numeric_limits<std::uint16_t>::max());
        bool corrupt = false;
        auto scan = m_tree.scan_range(
            m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
              auto dec = decode_val(raw);
              if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                corrupt = true;
                return false;
              }

              ExtentPtr ext{};
              std::memcpy(&ext, dec->second.data(), sizeof(ext));
              if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                  ext.logical_len > MAX_EXTENT_BYTES) {
                corrupt = true;
                return false;
              }

              auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
              if (!ext_end) {
                corrupt = true;
                return false;
              }

              if (k.offset_or_hash < run_end && *ext_end > blk_off) {
                any_overlap = true;
                if (k.offset_or_hash < blk_off || *ext_end > run_end) {
                  all_contained = false;
                  return false;
                }
              }

              return true;
            });
        if (!scan) {
          return std::unexpected(scan.error());
        }

        if (corrupt) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        can_batch = (!any_overlap || all_contained);
      }

      std::uint32_t write_blks = can_batch ? run_blocks : 1;
      std::size_t write_bytes = static_cast<std::size_t>(write_blks) * BLOCK_SIZE;
      auto chunk_span = data.subspan(done, write_bytes);

      auto new_lba = alloc_blocks(write_blks, AllocClass::User);
      if (!new_lba) {
        return std::unexpected(new_lba.error());
      }

      if (auto r = write_blocks(*new_lba, write_blks, chunk_span); !r) {
        return std::unexpected(r.error());
      }

      ExtentPtr ext{};
      ext.physical_len = static_cast<std::uint32_t>(write_bytes);
      ext.physical_lba = *new_lba;
      ext.logical_len = write_bytes;
      ext.generation = m_sb.next_extent_gen++;
      ext.checksum = ulib::crypto::Blake3::hash<16>(chunk_span);

      if (write_blks > 1) {
        std::uint64_t newly_mapped = write_blks;
        if (any_overlap) {
          newly_mapped = 0;
          for (std::uint32_t b = 0; b < write_blks; ++b) {
            auto cov =
                find_covering_extent(ino, blk_off + static_cast<std::uint64_t>(b) * BLOCK_SIZE);
            if (!cov) {
              return std::unexpected(cov.error());
            }

            if (!*cov) {
              ++newly_mapped;
            }
          }

          if (auto r = erase_extents_in_range(ino, blk_off, run_end, gen, AllocClass::User); !r) {
            return std::unexpected(r.error());
          }
        }

        if (auto r = put_main_record(extent_key(ino, blk_off, 0), std::as_bytes(std::span{&ext, 1}),
                                     gen, AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }

        inode->blocks += newly_mapped;
      } else {
        auto cov = find_covering_extent(ino, blk_off);
        if (!cov) {
          return std::unexpected(cov.error());
        }

        if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
          if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                       AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }

          if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
            if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation);
                !r) {
              return std::unexpected(r.error());
            }
          }
        } else {
          auto disambig = next_extent_disambiguator(ino, blk_off);
          if (!disambig) {
            return std::unexpected(disambig.error());
          }

          if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                       std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }

          if (!*cov) {
            inode->blocks += 1;
          } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
            if (auto r = maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                                   (*cov)->key, gen, AllocClass::User);
                !r) {
              return std::unexpected(r.error());
            }
          }
        }
      }

      done += write_bytes;
      continue;
    }

    std::size_t chunk = std::min<std::size_t>(remaining, BLOCK_SIZE - in_blk);
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    page.zero();
    if (*cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
      if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
        return std::unexpected(r.error());
      }
    }

    std::memcpy(page.data() + in_blk, data.data() + done, chunk);
    auto new_lba = alloc_blocks(1, AllocClass::User);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto r = write_block(*new_lba, page.span()); !r) {
      return std::unexpected(r.error());
    }

    ExtentPtr ext{};
    ext.physical_len = BLOCK_SIZE;
    ext.physical_lba = *new_lba;
    ext.logical_len = BLOCK_SIZE;
    ext.generation = m_sb.next_extent_gen++;
    ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

    if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
      if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                   AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
        if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation); !r) {
          return std::unexpected(r.error());
        }
      }
    } else {
      auto disambig = next_extent_disambiguator(ino, blk_off);
      if (!disambig) {
        return std::unexpected(disambig.error());
      }

      if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                   std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      if (!*cov) {
        inode->blocks += 1;
      } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
        if (auto r = maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                               (*cov)->key, gen, AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }
      }
    }

    done += chunk;
  }

  inode->size = new_size;
  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return data.size();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fallocate(std::uint64_t ino, std::uint64_t offset,
                                               std::uint64_t len) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (len == 0) {
    return {};
  }

  auto end_off = ulib::maths::checked_add(offset, len);
  if (!end_off) {
    return std::unexpected(FsError::OutOfBounds);
  }

  auto aligned_end = ulib::maths::align_up_checked(*end_off, BLOCK_SIZE);
  if (!aligned_end) {
    return std::unexpected(FsError::OutOfBounds);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (inode->blocks == 0 && inode->size > 0) {
    if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return r;
    }
  }

  std::uint64_t cur = ulib::maths::align_down(offset, BLOCK_SIZE);
  while (cur < *aligned_end) {
    auto cov = find_covering_extent(ino, cur);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (*cov) {
      cur = (*cov)->end_off;
      continue;
    }

    std::uint64_t rem_blks = (*aligned_end - cur) / BLOCK_SIZE;
    std::uint32_t run_blks =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(rem_blks, MAX_EXTENT_BLOCKS));

    ExtentPtr ext{};
    ext.physical_len = 0;
    ext.physical_lba = 0;
    ext.logical_len = static_cast<std::uint64_t>(run_blks) * BLOCK_SIZE;
    ext.generation = m_sb.next_extent_gen++;

    if (auto r = put_main_record(extent_key(ino, cur, 0), std::as_bytes(std::span{&ext, 1}), gen,
                                 AllocClass::User, ValFlags::Unwritten);
        !r) {
      return r;
    }

    inode->blocks += run_blks;
    cur += ext.logical_len;
  }

  if (*end_off > inode->size) {
    inode->size = *end_off;
  }

  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate(std::uint64_t ino, std::uint64_t new_size) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (new_size == inode->size) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;

  if (new_size == 0) {
    if (inode->blocks == 0) {
      if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::Reclaim);
          !r && r.error() != FsError::NotFound) {
        return r;
      }
    } else {
      if (auto r = erase_all_extents(ino, gen, AllocClass::Reclaim); !r) {
        return r;
      }

      inode->blocks = 0;
    }
  } else if (new_size < inode->size) {
    if (inode->blocks == 0) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
      auto res = get_main_record(inline_key(ino), buf);
      if (!res && res.error() != FsError::NotFound) {
        return std::unexpected(res.error());
      }

      if (res && res->second > new_size) {
        if (auto r = put_main_record(inline_key(ino),
                                     std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                                     AllocClass::Reclaim);
            !r) {
          return r;
        }
      }
    } else {
      auto keep_end = ulib::maths::align_up_checked(new_size, BLOCK_SIZE);
      if (!keep_end) {
        return std::unexpected(FsError::OutOfBounds);
      }

      std::size_t tail_off = static_cast<std::size_t>(new_size % BLOCK_SIZE);
      bool tail_zeroed_via_straddle = false;

      if (*keep_end > 0) {
        while (true) {
          std::uint64_t scan_lo =
              *keep_end >= MAX_EXTENT_BYTES ? (*keep_end - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
          Key lo = extent_key(ino, scan_lo, 0);
          Key hi = extent_key(ino, *keep_end - 1, std::numeric_limits<std::uint16_t>::max());

          std::optional<Key> straddle_key{};
          ExtentPtr straddle_ext{};
          ValFlags straddle_flags{ValFlags::None};
          bool corrupt = false;
          auto scan = m_tree.scan_range(
              m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
                auto dec = decode_val(raw);
                if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                  corrupt = true;
                  return false;
                }

                ExtentPtr ext{};
                std::memcpy(&ext, dec->second.data(), sizeof(ext));
                if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                    ext.logical_len > MAX_EXTENT_BYTES) {
                  corrupt = true;
                  return false;
                }

                auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
                if (!ext_end) {
                  corrupt = true;
                  return false;
                }

                if (k.offset_or_hash < *keep_end && *ext_end > *keep_end) {
                  straddle_key = k;
                  straddle_ext = ext;
                  straddle_flags = dec->first.val_flags;
                  return false;
                }

                return true;
              });
          if (!scan) {
            return std::unexpected(scan.error());
          }

          if (corrupt) [[unlikely]] {
            return std::unexpected(FsError::CorruptNode);
          }

          if (!straddle_key) {
            break;
          }

          std::uint64_t kept_bytes = *keep_end - straddle_key->offset_or_hash;
          std::uint32_t kept_blks = static_cast<std::uint32_t>(kept_bytes / BLOCK_SIZE);
          std::uint64_t old_blks = straddle_ext.logical_len / BLOCK_SIZE;

          if (erebus::has_flag(straddle_flags, ValFlags::Unwritten)) {
            straddle_ext.logical_len = kept_bytes;
            straddle_ext.generation = m_sb.next_extent_gen++;
            if (auto r = put_main_record(*straddle_key, std::as_bytes(std::span{&straddle_ext, 1}),
                                         gen, AllocClass::Reclaim, straddle_flags);
                !r) {
              return r;
            }
          } else {
            std::uint32_t phys_blks = straddle_ext.physical_len / BLOCK_SIZE;
            if (phys_blks == 0 || phys_blks > MAX_EXTENT_BLOCKS ||
                (straddle_ext.physical_len % BLOCK_SIZE) != 0 || kept_blks > phys_blks) {
              return std::unexpected(FsError::CorruptNode);
            }

            AlignedPage<Cache> ext_buf{m_cache, straddle_ext.physical_len};
            if (!ext_buf.valid()) {
              return std::unexpected(FsError::OutOfMemory);
            }

            if (auto r = read_blocks(straddle_ext.physical_lba, phys_blks, ext_buf.span()); !r) {
              return r;
            }

            if (ulib::crypto::Blake3::hash<16>(ext_buf.span()) != straddle_ext.checksum)
                [[unlikely]] {
              return std::unexpected(FsError::ChecksumMismatch);
            }

            if (tail_off != 0) {
              std::size_t zero_from = new_size - straddle_key->offset_or_hash;
              if (zero_from < kept_bytes) {
                std::memset(ext_buf.data() + zero_from, 0,
                            static_cast<std::size_t>(kept_bytes) - zero_from);
                tail_zeroed_via_straddle = true;
              }
            }

            auto new_lba = alloc_blocks(kept_blks, AllocClass::Reclaim);
            if (!new_lba) {
              return std::unexpected(new_lba.error());
            }

            auto kept_span = ext_buf.span().first(static_cast<std::size_t>(kept_bytes));
            if (auto r = write_blocks(*new_lba, kept_blks, kept_span); !r) {
              return r;
            }

            ExtentPtr trimmed{};
            trimmed.physical_len = static_cast<std::uint32_t>(kept_bytes);
            trimmed.physical_lba = *new_lba;
            trimmed.logical_len = kept_bytes;
            trimmed.generation = m_sb.next_extent_gen++;
            trimmed.checksum = ulib::crypto::Blake3::hash<16>(kept_span);

            if (auto r = put_main_record(*straddle_key, std::as_bytes(std::span{&trimmed, 1}), gen,
                                         AllocClass::Reclaim);
                !r) {
              return r;
            }

            if (auto r = free_extent_blocks(straddle_ext.physical_lba, phys_blks,
                                            straddle_ext.generation);
                !r) {
              return r;
            }
          }

          std::uint64_t dropped_blks = old_blks > kept_blks ? (old_blks - kept_blks) : 0;
          inode->blocks = inode->blocks > dropped_blks ? (inode->blocks - dropped_blks) : 0;
        }
      }

      if (tail_off != 0) {
        std::uint64_t tail_blk = ulib::maths::align_down(new_size, BLOCK_SIZE);
        auto cov = find_covering_extent(ino, tail_blk);
        if (!cov) {
          return std::unexpected(cov.error());
        }

        bool need_zero = *cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten) &&
                         (!tail_zeroed_via_straddle || (*cov)->ptr.logical_len == BLOCK_SIZE);
        if (need_zero) {
          AlignedPage<Cache> page{m_cache};
          if (!page.valid()) {
            return std::unexpected(FsError::OutOfMemory);
          }

          std::uint64_t rel_blk = (tail_blk - (*cov)->start_off) / BLOCK_SIZE;
          if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
            return r;
          }

          std::memset(page.data() + tail_off, 0, BLOCK_SIZE - tail_off);
          auto new_lba = alloc_blocks(1, AllocClass::Reclaim);
          if (!new_lba) {
            return std::unexpected(new_lba.error());
          }

          if (auto r = write_block(*new_lba, page.span()); !r) {
            return r;
          }

          ExtentPtr ext{};
          ext.physical_len = BLOCK_SIZE;
          ext.physical_lba = *new_lba;
          ext.logical_len = BLOCK_SIZE;
          ext.generation = m_sb.next_extent_gen++;
          ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

          if ((*cov)->start_off == tail_blk && (*cov)->ptr.logical_len == BLOCK_SIZE) {
            if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                         AllocClass::Reclaim);
                !r) {
              return r;
            }

            if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation);
                !r) {
              return r;
            }
          } else {
            auto disambig = next_extent_disambiguator(ino, tail_blk);
            if (!disambig) {
              return std::unexpected(disambig.error());
            }

            if (auto r =
                    put_main_record(extent_key(ino, tail_blk, *disambig),
                                    std::as_bytes(std::span{&ext, 1}), gen, AllocClass::Reclaim);
                !r) {
              return r;
            }
          }
        }
      }

      while (true) {
        std::optional<Key> to_erase{};
        ExtentPtr ext{};
        ValFlags flags{ValFlags::None};
        bool corrupt = false;
        auto scan = m_tree.scan_range(m_sb.main_root, extent_key(ino, *keep_end, 0),
                                      extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                                 std::numeric_limits<std::uint16_t>::max()),
                                      [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                        auto dec = decode_val(raw);
                                        if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                          corrupt = true;
                                          return false;
                                        }

                                        to_erase = k;
                                        flags = dec->first.val_flags;
                                        std::memcpy(&ext, dec->second.data(), sizeof(ext));
                                        return false;
                                      });
        if (!scan) {
          return std::unexpected(scan.error());
        }

        if (corrupt) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        if (!to_erase) {
          break;
        }

        if (auto r = erase_main_record(*to_erase, gen, AllocClass::Reclaim); !r) {
          return r;
        }

        if (!erebus::has_flag(flags, ValFlags::Unwritten) && ext.physical_len > 0) {
          std::uint64_t blks = ext.physical_len / BLOCK_SIZE;
          if (auto r = free_extent_blocks(ext.physical_lba, blks, ext.generation); !r) {
            return r;
          }

          inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
        } else {
          std::uint64_t blks = ext.logical_len / BLOCK_SIZE;
          inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
        }
      }
    }
  } else if (inode->blocks == 0 && new_size > MAX_INLINE_DATA_BYTES && inode->size > 0) {
    if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return r;
    }
  }

  bool is_shrink = new_size < inode->size;
  inode->size = new_size;
  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen, is_shrink ? AllocClass::Reclaim : AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}
}  // namespace orbis

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<typename Volume<Dev, Cache, Rt>::ResolvedDirEnt> Volume<Dev, Cache, Rt>::find_dirent(
    std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = dirent_key(dir_ino, h, 0);
  Key hi = dirent_key(dir_ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found = false;
  bool corrupt = false;
  ResolvedDirEnt match{};
  auto r = m_tree.scan_range(
      m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
        auto decoded = decode_val(raw);
        if (!decoded || decoded->second.size() < sizeof(DirEntValHeader)) {
          corrupt = true;
          return false;
        }

        DirEntValHeader hdr{};
        std::memcpy(&hdr, decoded->second.data(), sizeof(hdr));
        if (decoded->second.size() != sizeof(DirEntValHeader) + hdr.name_len) {
          corrupt = true;
          return false;
        }

        std::string_view stored{reinterpret_cast<const char*>(decoded->second.data() + sizeof(hdr)),
                                hdr.name_len};
        if (stored == name) {
          match.hdr = hdr;
          match.name_hash = k.offset_or_hash;
          match.disambiguator = k.disambiguator;
          found = true;
          return false;
        }

        return true;
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (corrupt) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  return match;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint16_t> Volume<Dev, Cache, Rt>::next_free_disambiguator(
    std::uint64_t dir_ino, std::uint64_t name_hash) noexcept {
  Key lo = dirent_key(dir_ino, name_hash, 0);
  Key hi = dirent_key(dir_ino, name_hash, std::numeric_limits<std::uint16_t>::max());
  std::uint32_t candidate = 0;
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key& k, std::span<const std::byte>) noexcept {
                               if (k.disambiguator == candidate) {
                                 ++candidate;
                                 return true;
                               }

                               return false;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (candidate > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  return static_cast<std::uint16_t>(candidate);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::insert_dirent(InodeVal& parent, std::string_view name,
                                                   std::uint64_t target_ino, FileType type,
                                                   std::uint64_t gen, AllocClass cls) noexcept {
  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  auto disambig = next_free_disambiguator(parent.object_id, h);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  std::uint64_t seq = parent.next_dir_seq++;
  DirEntValHeader hdr{};
  hdr.target_ino = target_ino;
  hdr.dir_seq = seq;
  hdr.name_len = static_cast<std::uint16_t>(name.size());
  hdr.file_type = type;

  std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
  std::memcpy(raw.data(), &hdr, sizeof(hdr));
  std::memcpy(raw.data() + sizeof(hdr), name.data(), name.size());

  auto r = put_main_record(dirent_key(parent.object_id, h, *disambig),
                           std::span{raw.data(), sizeof(hdr) + name.size()}, gen, cls);
  if (!r) {
    return r;
  }

  DirSeqVal seq_val{h, *disambig, 0, 0};
  if (r = put_main_record(dirseq_key(parent.object_id, seq), std::as_bytes(std::span{&seq_val, 1}),
                          gen, cls);
      !r) {
    return r;
  }

  parent.size += 1;
  parent.mtime_ns = m_rt.now_ns();
  parent.ctime_ns = parent.mtime_ns;
  return write_inode(parent, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::remove_dirent(InodeVal& parent, const ResolvedDirEnt& ent,
                                                   std::uint64_t gen, AllocClass cls) noexcept {
  auto r =
      erase_main_record(dirent_key(parent.object_id, ent.name_hash, ent.disambiguator), gen, cls);
  if (!r) {
    return r;
  }

  if (r = erase_main_record(dirseq_key(parent.object_id, ent.hdr.dir_seq), gen, cls); !r) {
    return r;
  }

  if (parent.size > 0) {
    parent.size -= 1;
  }

  parent.mtime_ns = m_rt.now_ns();
  parent.ctime_ns = parent.mtime_ns;
  return write_inode(parent, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::is_dir_empty(std::uint64_t dir_ino) noexcept {
  bool has_entry = false;
  Key lo = dirent_key(dir_ino, 0, 0);
  Key hi = dirent_key(dir_ino, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max());

  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key&, std::span<const std::byte>) noexcept {
                               has_entry = true;
                               return false;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  return !has_entry;
}

// Dynamic DFS stack (backed by PageCacheBackend) rejects moving a directory into any descendant.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::is_descendant(std::uint64_t candidate_ino,
                                                   std::uint64_t ancestor_ino) noexcept {
  if (candidate_ino == ancestor_ino) {
    return true;
  }

  if (candidate_ino == ROOT_INODE_ID) {
    return false;
  }

  std::size_t cap_bytes = BLOCK_SIZE;
  AlignedPage<Cache> stack_buf{m_cache, cap_bytes};
  if (!stack_buf.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::size_t sp = 0;
  auto push_dir = [&](std::uint64_t ino) noexcept -> Result<void> {
    std::size_t cap_entries = cap_bytes / sizeof(std::uint64_t);
    if (sp == cap_entries) {
      if (cap_bytes > std::numeric_limits<std::size_t>::max() / 2) {
        return std::unexpected(FsError::OutOfMemory);
      }

      std::size_t next_bytes = cap_bytes * 2;
      AlignedPage<Cache> grown{m_cache, next_bytes};
      if (!grown.valid()) {
        return std::unexpected(FsError::OutOfMemory);
      }

      std::memcpy(grown.data(), stack_buf.data(), sp * sizeof(std::uint64_t));
      stack_buf = std::move(grown);
      cap_bytes = next_bytes;
    }

    auto* arr = reinterpret_cast<std::uint64_t*>(stack_buf.data());
    arr[sp++] = ino;
    return {};
  };

  if (auto p = push_dir(ancestor_ino); !p) {
    return std::unexpected(p.error());
  }

  while (sp > 0) {
    std::uint64_t cur = reinterpret_cast<const std::uint64_t*>(stack_buf.data())[--sp];
    Key lo = dirent_key(cur, 0, 0);
    Key hi = dirent_key(cur, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    bool matched = false;
    bool corrupt = false;
    FsError push_err = FsError::Ok;
    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key&, std::span<const std::byte> raw) noexcept {
                                 auto dec = decode_val(raw);
                                 if (!dec || dec->second.size() < sizeof(DirEntValHeader)) {
                                   corrupt = true;
                                   return false;
                                 }

                                 DirEntValHeader hdr{};
                                 std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
                                 if (hdr.file_type != FileType::Directory) {
                                   return true;
                                 }

                                 if (hdr.target_ino == candidate_ino) {
                                   matched = true;
                                   return false;
                                 }

                                 if (auto p = push_dir(hdr.target_ino); !p) {
                                   push_err = p.error();
                                   return false;
                                 }

                                 return true;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (corrupt) {
      return std::unexpected(FsError::CorruptNode);
    }

    if (push_err != FsError::Ok) {
      return std::unexpected(push_err);
    }

    if (matched) {
      return true;
    }
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_inode_records_of_type(std::uint64_t ino, RecordType type,
                                                                 std::uint64_t gen,
                                                                 AllocClass cls) noexcept {
  Key lo{ino, 0, 0, 0, type, KeyFlags::None};
  Key hi{ino,  std::numeric_limits<std::uint64_t>::max(),
         0,    std::numeric_limits<std::uint16_t>::max(),
         type, KeyFlags::None};

  while (true) {
    std::array<Key, 32> batch{};
    std::size_t n = 0;
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte>) noexcept {
                                    batch[n++] = k;
                                    return n < batch.size();
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (n == 0) {
      return {};
    }

    for (std::size_t i = 0; i < n; ++i) {
      if (auto er = erase_main_record(batch[i], gen, cls); !er) {
        return er;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reclaim_inode_data_and_record(const InodeVal& inode,
                                                                   std::uint64_t gen,
                                                                   AllocClass cls) noexcept {
  if (inode.blocks == 0) {
    if (auto er = erase_main_record(inline_key(inode.object_id), gen, cls);
        !er && er.error() != FsError::NotFound) {
      return er;
    }
  } else if (auto r = erase_all_extents(inode.object_id, gen, cls); !r) {
    return r;
  }

  // CoW erases preserve any active snapshot's Xattr and Acl records.
  if (auto r = erase_inode_records_of_type(inode.object_id, RecordType::Xattr, gen, cls); !r) {
    return r;
  }

  if (auto r = erase_inode_records_of_type(inode.object_id, RecordType::Acl, gen, cls); !r) {
    return r;
  }

  return erase_main_record(inode_key(inode.object_id), gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::release_unlinked_inode(InodeVal& target, std::uint64_t gen,
                                                            AllocClass cls) noexcept {
  if (target.nlink > 1) {
    target.nlink -= 1;
    target.ctime_ns = m_rt.now_ns();
    return write_inode(target, gen, cls);
  }

  if (open_refcount(target.object_id) > 0) {
    target.nlink = 0;
    target.ctime_ns = m_rt.now_ns();
    if (auto r = write_inode(target, gen, cls); !r) {
      return r;
    }

    OrphanVal ov{target.object_id};
    return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                           cls);
  }

  return reclaim_inode_data_and_record(target, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::release_unlinked_dir(InodeVal& target, std::uint64_t gen,
                                                          AllocClass cls) noexcept {
  if (open_refcount(target.object_id) > 0) {
    target.nlink = 0;
    target.ctime_ns = m_rt.now_ns();
    if (auto r = write_inode(target, gen, cls); !r) {
      return r;
    }

    OrphanVal ov{target.object_id};
    return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                           cls);
  }

  return reclaim_inode_data_and_record(target, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::reclaim_orphans() noexcept {
  std::size_t reclaimed = 0;
  Key lo = orphan_key(0);
  Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());

  while (true) {
    std::optional<std::uint64_t> orphan_ino{};
    bool corrupt = false;
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    if (!dec || dec->second.size() != sizeof(OrphanVal)) {
                                      corrupt = true;
                                      return false;
                                    }

                                    OrphanVal ov{};
                                    std::memcpy(&ov, dec->second.data(), sizeof(ov));
                                    if (ov.inode_id != k.offset_or_hash) {
                                      corrupt = true;
                                      return false;
                                    }

                                    orphan_ino = ov.inode_id;
                                    return false;
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!orphan_ino) {
      return reclaimed;
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    std::uint64_t gen = m_sb.generation + 1;
    auto inode = read_inode(*orphan_ino);
    if (inode) {
      if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
        return std::unexpected(r.error());
      }
    } else if (inode.error() != FsError::NotFound) {
      return std::unexpected(inode.error());
    }

    if (auto r = erase_main_record(orphan_key(*orphan_ino), gen, AllocClass::Reclaim); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    ++reclaimed;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::open_inode(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  std::uint32_t refs = open_refcount(ino);
  if (refs == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (!m_open_refs.insert(ino, refs + 1)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::close_inode(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::uint32_t refs = open_refcount(ino);
  if (refs == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (refs > 1) {
    if (!m_open_refs.insert(ino, refs - 1)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    return {};
  }

  if (!m_read_only) {
    auto inode = read_inode(ino);
    if (inode && inode->nlink == 0) {
      TxGuard tx{*this};
      if (auto r = tx.begin(); !r) {
        return r;
      }

      std::uint64_t gen = m_sb.generation + 1;
      if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
        return r;
      }

      if (auto r = erase_main_record(orphan_key(ino), gen, AllocClass::Reclaim);
          !r && r.error() != FsError::NotFound) {
        return r;
      }

      if (auto r = tx.commit(); !r) {
        return r;
      }
    } else if (!inode && inode.error() != FsError::NotFound) {
      return std::unexpected(inode.error());
    }
  }

  (void)m_open_refs.erase(ino);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<InodeVal> Volume<Dev, Cache, Rt>::stat(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_inode(ino);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::lookup(std::uint64_t dir_ino,
                                                     std::string_view name) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  return ent->hdr.target_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::create_file(std::uint64_t dir_ino,
                                                          std::string_view name,
                                                          std::uint32_t perms) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFREG | (perms & MODE_PERM_MASK);
  inode.nlink = 1;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Regular, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::mkdir(std::uint64_t dir_ino, std::string_view name,
                                                    std::uint32_t perms) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (dir->nlink == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFDIR | (perms & MODE_PERM_MASK);
  inode.nlink = 2;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;
  inode.next_dir_seq = 1;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  dir->nlink += 1;
  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Directory, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::symlink(std::uint64_t dir_ino, std::string_view name,
                                                      std::string_view target) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  if (target.empty() || target.size() > MAX_INLINE_DATA_BYTES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFLNK | 0777;
  inode.size = target.size();
  inode.nlink = 1;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  auto target_bytes = std::as_bytes(std::span{target.data(), target.size()});
  if (auto r = put_main_record(inline_key(new_ino), target_bytes, gen, AllocClass::User); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Symlink, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::readlink(std::uint64_t ino,
                                                     std::span<char> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (!inode->is_symlink()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (inode->size > MAX_INLINE_DATA_BYTES || inode->size > out.size()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
  auto res = get_main_record(inline_key(ino), buf);
  if (!res) {
    return std::unexpected(res.error());
  }

  if (res->second != inode->size) {
    return std::unexpected(FsError::CorruptNode);
  }

  std::memcpy(out.data(), buf.data(), res->second);
  return res->second;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::readdir(std::uint64_t dir_ino, std::uint64_t start_seq,
                                             Fn&& visitor) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  Key lo = dirseq_key(dir_ino, start_seq);
  Key hi = dirseq_key(dir_ino, std::numeric_limits<std::uint64_t>::max());
  FsError scan_err = FsError::Ok;

  auto r = m_tree.scan_range(
      m_sb.main_root, lo, hi, [&](const Key& seq_k, std::span<const std::byte> seq_raw) noexcept {
        auto seq_dec = decode_val(seq_raw);
        if (!seq_dec || seq_dec->second.size() != sizeof(DirSeqVal)) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirSeqVal sv{};
        std::memcpy(&sv, seq_dec->second.data(), sizeof(sv));

        std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
        auto ent = get_main_record(dirent_key(dir_ino, sv.name_hash, sv.disambiguator), raw);
        if (!ent) {
          scan_err = ent.error() == FsError::NotFound ? FsError::CorruptNode : ent.error();
          return false;
        }

        if (ent->second < sizeof(DirEntValHeader)) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirEntValHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        if (ent->second != sizeof(DirEntValHeader) + hdr.name_len) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirEntryView view{};
        view.ino = hdr.target_ino;
        view.dir_seq = seq_k.offset_or_hash;
        view.file_type = hdr.file_type;
        view.name =
            std::string_view{reinterpret_cast<const char*>(raw.data() + sizeof(hdr)), hdr.name_len};
        return visitor(view);
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (scan_err != FsError::Ok) [[unlikely]] {
    return std::unexpected(scan_err);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::unlink(std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return m;
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  auto target = read_inode(ent->hdr.target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (target->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = release_unlinked_inode(*target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rmdir(std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return m;
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  auto target = read_inode(ent->hdr.target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (!target->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  if (target->size != 0) {
    return std::unexpected(FsError::DirectoryNotEmpty);
  }

  auto empty = is_dir_empty(target->object_id);
  if (!empty) {
    return std::unexpected(empty.error());
  }

  if (!*empty) {
    return std::unexpected(FsError::DirectoryNotEmpty);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (dir->nlink > 2) {
    dir->nlink -= 1;
  }

  if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = release_unlinked_dir(*target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rename(std::uint64_t old_dir_ino, std::string_view old_name,
                                            std::uint64_t new_dir_ino,
                                            std::string_view new_name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(old_name); !v) {
    return v;
  }

  if (auto v = validate_name(new_name); !v) {
    return v;
  }

  auto old_dir = read_inode(old_dir_ino);
  if (!old_dir) {
    return std::unexpected(old_dir.error());
  }

  if (!old_dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (old_dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*old_dir); !m) {
    return m;
  }

  bool same_dir = (old_dir_ino == new_dir_ino);
  InodeVal new_dir = *old_dir;
  if (!same_dir) {
    auto nd = read_inode(new_dir_ino);
    if (!nd) {
      return std::unexpected(nd.error());
    }

    if (!nd->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (nd->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (auto m = check_mutable(*nd); !m) {
      return m;
    }

    new_dir = *nd;
  }

  auto src_ent = find_dirent(old_dir_ino, old_name);
  if (!src_ent) {
    return std::unexpected(src_ent.error());
  }

  auto src_ino = read_inode(src_ent->hdr.target_ino);
  if (!src_ino) {
    return std::unexpected(src_ino.error());
  }

  if (auto m = check_mutable(*src_ino); !m) {
    return m;
  }

  if (same_dir && old_name == new_name) {
    return {};
  }

  if (src_ino->is_dir() && !same_dir) {
    auto cycle = is_descendant(new_dir_ino, src_ino->object_id);
    if (!cycle) {
      return std::unexpected(cycle.error());
    }

    if (*cycle) {
      return std::unexpected(FsError::InvalidArgument);
    }
  }

  std::optional<ResolvedDirEnt> dst_ent{};
  std::optional<InodeVal> dst_ino{};
  if (auto found = find_dirent(new_dir_ino, new_name); found) {
    dst_ent = *found;
    auto di = read_inode(found->hdr.target_ino);
    if (!di) {
      return std::unexpected(di.error());
    }

    if (auto m = check_mutable(*di); !m) {
      return m;
    }

    if (src_ino->is_dir() && !di->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (!src_ino->is_dir() && di->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (di->is_dir()) {
      if (di->size != 0) {
        return std::unexpected(FsError::DirectoryNotEmpty);
      }

      auto empty = is_dir_empty(di->object_id);
      if (!empty) {
        return std::unexpected(empty.error());
      }

      if (!*empty) {
        return std::unexpected(FsError::DirectoryNotEmpty);
      }
    }

    dst_ino = *di;
  } else if (found.error() != FsError::NotFound) {
    return std::unexpected(found.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  InodeVal& dst_parent = same_dir ? *old_dir : new_dir;

  if (dst_ent) {
    if (dst_ino->is_dir() && dst_parent.nlink > 2) {
      dst_parent.nlink -= 1;
    }

    if (auto r = remove_dirent(dst_parent, *dst_ent, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (dst_ino->object_id != src_ino->object_id) {
      if (dst_ino->is_dir()) {
        if (auto r = release_unlinked_dir(*dst_ino, gen, AllocClass::Reclaim); !r) {
          return r;
        }
      } else if (auto r = release_unlinked_inode(*dst_ino, gen, AllocClass::Reclaim); !r) {
        return r;
      }
    }
  }

  if (src_ino->is_dir() && !same_dir) {
    if (old_dir->nlink > 2) {
      old_dir->nlink -= 1;
    }

    dst_parent.nlink += 1;
  }

  if (auto r = remove_dirent(*old_dir, *src_ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = insert_dirent(dst_parent, new_name, src_ino->object_id, src_ent->hdr.file_type, gen,
                             AllocClass::Reclaim);
      !r) {
    return r;
  }

  src_ino->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*src_ino, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_flags(std::uint64_t ino, InodeFlags flags) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  inode->flags = flags;
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::chmod(std::uint64_t ino, std::uint32_t mode) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  inode->mode = (inode->mode & MODE_TYPE_MASK) | (mode & MODE_PERM_MASK);
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::chown(std::uint64_t ino, std::uint32_t uid,
                                           std::uint32_t gid) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  inode->uid = uid;
  inode->gid = gid;
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::utimens(std::uint64_t ino, std::uint64_t atime_ns,
                                             std::uint64_t mtime_ns) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t now = m_rt.now_ns();
  if (atime_ns != UTIME_OMIT) {
    inode->atime_ns = (atime_ns == UTIME_NOW) ? now : atime_ns;
  }

  if (mtime_ns != UTIME_OMIT) {
    inode->mtime_ns = (mtime_ns == UTIME_NOW) ? now : mtime_ns;
  }

  inode->ctime_ns = now;
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::link(std::uint64_t dir_ino, std::string_view name,
                                          std::uint64_t target_ino) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto parent = read_inode(dir_ino);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  if (!parent->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (parent->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*parent); !m) {
    return m;
  }

  auto target = read_inode(target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (target->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (target->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  if (target->nlink == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  FileType ft = target->is_symlink() ? FileType::Symlink : FileType::Regular;
  if (auto r = insert_dirent(*parent, name, target_ino, ft, gen, AllocClass::User); !r) {
    return r;
  }

  std::uint64_t now = m_rt.now_ns();
  ++target->nlink;
  target->ctime_ns = now;
  parent->mtime_ns = now;
  parent->ctime_ns = now;

  if (auto r = write_inode(*target, gen, AllocClass::User); !r) {
    return r;
  }

  if (auto r = write_inode(*parent, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::setxattr(std::uint64_t ino, std::string_view name,
                                              std::span<const std::byte> value) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN || value.size() > MAX_XATTR_VALUE_BYTES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  // Scan the full hash bucket so a deleted slot cannot mask an existing name at a higher
  // disambiguator and create duplicate entries.
  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found_slot = false;
  std::uint16_t match_slot = 0;
  std::uint32_t first_free = 0;
  bool found_hole = false;
  FsError scan_err = FsError::Ok;

  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            if (!found_hole) {
              if (k.disambiguator == first_free) {
                ++first_free;
              } else if (k.disambiguator > first_free) {
                found_hole = true;
              }
            }

            std::string_view existing_name{
                reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)), hdr.name_len};
            if (existing_name == name) {
              found_slot = true;
              match_slot = k.disambiguator;
              return false;
            }

            return true;
          });
      !r) {
    return r;
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  if (!found_slot && first_free > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  std::uint16_t slot = found_slot ? match_slot : static_cast<std::uint16_t>(first_free);

  std::array<std::byte, sizeof(XattrValHeader) + MAX_XATTR_NAME_LEN + MAX_XATTR_VALUE_BYTES>
      scratch{};
  XattrValHeader hdr{};
  hdr.name_len = static_cast<std::uint16_t>(name.size());
  hdr.value_len = static_cast<std::uint16_t>(value.size());
  std::size_t total = sizeof(hdr) + name.size() + value.size();
  std::memcpy(scratch.data(), &hdr, sizeof(hdr));
  std::memcpy(scratch.data() + sizeof(hdr), name.data(), name.size());
  if (!value.empty()) {
    std::memcpy(scratch.data() + sizeof(hdr) + name.size(), value.data(), value.size());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = put_main_record(xattr_key(ino, h, slot), std::span{scratch}.first(total), gen,
                               AllocClass::User);
      !r) {
    return r;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::getxattr(std::uint64_t ino, std::string_view name,
                                                     std::span<std::byte> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found = false;
  std::size_t val_len = 0;
  FsError scan_err = FsError::Ok;

  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key&, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view cand{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            if (cand == name) {
              found = true;
              val_len = hdr.value_len;
              if (!out.empty()) {
                if (out.size() < val_len) {
                  scan_err = FsError::OutOfBounds;
                  return false;
                }

                if (val_len > 0) {
                  std::memcpy(out.data(), dec->second.data() + sizeof(hdr) + hdr.name_len, val_len);
                }
              }

              return false;
            }

            return true;
          });
      !r) {
    return std::unexpected(r.error());
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  return val_len;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::removexattr(std::uint64_t ino,
                                                 std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  Key target{};
  bool found = false;
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view cand{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            if (cand == name) {
              target = k;
              found = true;
              return false;
            }

            return true;
          });
      !r) {
    return r;
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = erase_main_record(target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::listxattr(std::uint64_t ino, Fn&& visitor) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  Key lo = xattr_key(ino, 0, 0);
  Key hi = xattr_key(ino, std::numeric_limits<std::uint64_t>::max(),
                     std::numeric_limits<std::uint16_t>::max());
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key&, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view name{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            return visitor(name);
          });
      !r) {
    return r;
  }

  return scan_err == FsError::Ok ? Result<void>{} : std::unexpected(scan_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_acl(std::uint64_t ino,
                                             std::span<const AclEntry> entries) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (entries.size() > MAX_ACL_ENTRIES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (entries.empty()) {
    if (auto er = erase_main_record(acl_key(ino), gen, AllocClass::Reclaim);
        !er && er.error() != FsError::NotFound) {
      return er;
    }
  } else {
    std::array<std::byte, sizeof(AclValHeader) + MAX_ACL_ENTRIES * sizeof(AclEntry)> buf{};
    AclValHeader hdr{.entry_count = static_cast<std::uint16_t>(entries.size()), .version = 1};
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    std::memcpy(buf.data() + sizeof(hdr), entries.data(), entries.size() * sizeof(AclEntry));

    if (auto r = put_main_record(
            acl_key(ino), std::span{buf}.first(sizeof(hdr) + entries.size() * sizeof(AclEntry)),
            gen, AllocClass::User);
        !r) {
      return r;
    }

    // Losslessly degrade Allow entries for Owner/Group/Everyone into POSIX rwx bits.
    std::uint32_t posix = 0;
    auto to_rwx = [](std::uint32_t p) noexcept -> std::uint32_t {
      std::uint32_t bits = 0;
      if ((p & static_cast<std::uint32_t>(AclPerm::Read)) != 0) bits |= 4u;
      if ((p & static_cast<std::uint32_t>(AclPerm::Write)) != 0) bits |= 2u;
      if ((p & static_cast<std::uint32_t>(AclPerm::Execute)) != 0) bits |= 1u;
      return bits;
    };

    for (const AclEntry& e : entries) {
      if (e.type != AclType::Allow) {
        continue;
      }

      if (e.tag == AclTag::Owner) {
        posix |= to_rwx(e.perms) << 6;
      } else if (e.tag == AclTag::Group) {
        posix |= to_rwx(e.perms) << 3;
      } else if (e.tag == AclTag::Everyone) {
        posix |= to_rwx(e.perms);
      }
    }

    inode->mode = (inode->mode & ~0777u) | posix;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::get_acl(std::uint64_t ino,
                                                    std::span<AclEntry> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  std::array<std::byte, sizeof(AclValHeader) + MAX_ACL_ENTRIES * sizeof(AclEntry)> buf{};
  auto rec = get_main_record(acl_key(ino), buf);
  if (!rec) {
    return std::unexpected(rec.error());
  }

  if (rec->second < sizeof(AclValHeader)) {
    return std::unexpected(FsError::CorruptNode);
  }

  AclValHeader hdr{};
  std::memcpy(&hdr, buf.data(), sizeof(hdr));
  if (hdr.entry_count > MAX_ACL_ENTRIES ||
      rec->second != sizeof(hdr) + static_cast<std::size_t>(hdr.entry_count) * sizeof(AclEntry)) {
    return std::unexpected(FsError::CorruptNode);
  }

  if (!out.empty()) {
    if (out.size() < hdr.entry_count) {
      return std::unexpected(FsError::OutOfBounds);
    }

    if (hdr.entry_count > 0) {
      std::memcpy(out.data(), buf.data() + sizeof(hdr),
                  static_cast<std::size_t>(hdr.entry_count) * sizeof(AclEntry));
    }
  }

  return hdr.entry_count;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::remove_acl(std::uint64_t ino) noexcept {
  return set_acl(ino, {});
}
}  // namespace orbis

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::inc_extent_refcount(std::uint64_t physical_lba,
                                                         std::uint32_t block_count) noexcept {
  if (physical_lba == 0 || block_count == 0) {
    return {};
  }

  RefcountVal cur{};
  if (m_refcounts.get(physical_lba, cur)) {
    if (cur.refcount == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    ++cur.refcount;
  } else {
    cur.physical_lba = physical_lba;
    cur.block_count = block_count;
    cur.refcount = 2;  // 1 implicit owner + 1 new clone
  }

  if (!m_refcounts.insert(physical_lba, cur) || !m_dirty_refcounts.insert(physical_lba, 1)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  m_sb.incompat_flags |= static_cast<std::uint64_t>(IncompatFlags::ExtentRefcounts);
  m_refcounts_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::free_extent_blocks(std::uint64_t physical_lba,
                                                        std::uint64_t block_count,
                                                        std::uint64_t ext_gen) noexcept {
  if (physical_lba == 0 || block_count == 0) {
    return {};
  }

  RefcountVal cur{};
  if (m_refcounts.get(physical_lba, cur) && cur.refcount > 1) {
    --cur.refcount;
    if (cur.refcount <= 1) {
      (void)m_refcounts.erase(physical_lba);
    } else if (!m_refcounts.insert(physical_lba, cur)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (!m_dirty_refcounts.insert(physical_lba, 1)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    m_refcounts_dirty = true;
    return {};
  }

  // Extents allocated before the newest snapshot watermark stay pinned until delete_snapshot().
  // Compare against m_max_snap_extent_gen (extent gen space), not m_max_snap_gen (SB epoch).
  if (m_active_snap_count > 0 && ext_gen < m_max_snap_extent_gen) {
    return {};
  }

  return free_blocks(physical_lba, block_count, 0, /*committed_data=*/true,
                     /*snapshot_aware=*/false);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::load_refcounts_and_snapshots() noexcept {
  m_refcounts.clear();
  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  m_next_snap_id = 1;
  m_active_snap_count = 0;
  m_max_snap_gen = 0;
  m_max_snap_extent_gen = 0;

  Key rc_lo = refcount_key(0);
  Key rc_hi = refcount_key(std::numeric_limits<std::uint64_t>::max());
  FsError scan_err = FsError::Ok;
  if (auto r =
          m_tree.scan_range(m_sb.main_root, rc_lo, rc_hi,
                            [&](const Key&, std::span<const std::byte> raw) noexcept {
                              auto dec = decode_val(raw);
                              if (!dec || dec->second.size() != sizeof(RefcountVal)) {
                                scan_err = FsError::CorruptNode;
                                return false;
                              }

                              RefcountVal rv{};
                              std::memcpy(&rv, dec->second.data(), sizeof(rv));
                              if (rv.refcount > 1 && !m_refcounts.insert(rv.physical_lba, rv)) {
                                scan_err = FsError::OutOfMemory;
                                return false;
                              }

                              return true;
                            });
      !r) {
    return r;
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  if (!m_sb.snap_root.empty()) {
    Key sn_lo = snapshot_key(0);
    Key sn_hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    if (auto r = m_tree.scan_range(m_sb.snap_root, sn_lo, sn_hi,
                                   [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                     auto dec = decode_val(raw);
                                     if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                                       scan_err = FsError::CorruptNode;
                                       return false;
                                     }

                                     SnapshotVal sv{};
                                     std::memcpy(&sv, dec->second.data(), sizeof(sv));
                                     if (sv.snap_id == 0 || sv.snap_id != k.snapshot_id ||
                                         sv.name_len == 0 || sv.name_len > MAX_SNAPSHOT_NAME_LEN) {
                                       scan_err = FsError::CorruptNode;
                                       return false;
                                     }

                                     ++m_active_snap_count;
                                     if (sv.snap_id >= m_next_snap_id &&
                                         sv.snap_id < std::numeric_limits<std::uint32_t>::max()) {
                                       m_next_snap_id = sv.snap_id + 1;
                                     }

                                     if (sv.created_gen > m_max_snap_gen) {
                                       m_max_snap_gen = sv.created_gen;
                                     }

                                     if (sv.created_extent_gen > m_max_snap_extent_gen) {
                                       m_max_snap_extent_gen = sv.created_extent_gen;
                                     }

                                     return true;
                                   });
        !r) {
      return r;
    }

    if (scan_err != FsError::Ok) {
      return std::unexpected(scan_err);
    }
  }

  return {};
}

// Flushes only refcount keys modified since the last epoch commit (stage_wal = false).
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::flush_refcounts_to_tree(std::uint64_t next_gen) noexcept {
  if (!m_refcounts_dirty && m_dirty_refcounts.empty()) {
    return {};
  }

  Result<void> err{};
  m_dirty_refcounts.range(
      0, std::numeric_limits<std::uint64_t>::max(),
      [&](const std::uint64_t& lba, std::uint8_t) noexcept {
        RefcountVal rv{};
        if (m_refcounts.get(lba, rv) && rv.refcount > 1) {
          if (auto r = put_main_record(refcount_key(lba), std::as_bytes(std::span{&rv, 1}),
                                       next_gen, AllocClass::Reclaim, ValFlags::None,
                                       /*stage_wal=*/false);
              !r) {
            err = r;
            return false;
          }
        } else {
          if (auto er = erase_main_record(refcount_key(lba), next_gen, AllocClass::Reclaim,
                                          /*stage_wal=*/false);
              !er && er.error() != FsError::NotFound) {
            err = er;
            return false;
          }
        }

        return true;
      });
  if (!err) {
    return err;
  }

  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  return {};
}

// When `reclaim_out == nullptr`, records all reachable nodes and non-Unwritten data extents into
// `live`. Otherwise records nodes/extents exclusive to `root` into `*reclaim_out`, pruning any
// subtree whose root node is already present in `live`.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::collect_tree_blocks(const TreePtr& root,
                                                         ExtentMap<Cache>& live,
                                                         ExtentMap<Cache>* reclaim_out) noexcept {
  return m_tree.walk_tree(
      root,
      [&](const TreePtr& ptr) noexcept -> Result<bool> {
        if (reclaim_out != nullptr) {
          if (live.contains(ptr.lba, 1)) {
            return false;
          }

          if (auto r = reclaim_out->insert(ptr.lba, 1); !r) {
            return std::unexpected(r.error());
          }

          return true;
        }

        if (live.contains(ptr.lba, 1)) {
          return false;
        }

        if (auto r = live.insert(ptr.lba, 1); !r) {
          return std::unexpected(r.error());
        }

        return true;
      },
      [&](const Key& k, std::span<const std::byte> raw) noexcept -> Result<bool> {
        if (k.record_type != RecordType::Extent) {
          return true;
        }

        auto dec = decode_val(raw);
        if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
          return std::unexpected(FsError::CorruptNode);
        }

        if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
          return true;
        }

        ExtentPtr ext{};
        std::memcpy(&ext, dec->second.data(), sizeof(ext));
        if (ext.physical_lba == 0 || ext.physical_len == 0) {
          return true;
        }

        if ((ext.physical_len % BLOCK_SIZE) != 0) {
          return std::unexpected(FsError::CorruptNode);
        }

        std::uint64_t blks = ext.physical_len / BLOCK_SIZE;
        ExtentMap<Cache>& dst = (reclaim_out != nullptr) ? *reclaim_out : live;
        if (auto r = dst.insert(ext.physical_lba, blks); !r) {
          return std::unexpected(r.error());
        }

        return true;
      });
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint32_t> Volume<Dev, Cache, Rt>::create_snapshot(
    std::string_view name, std::uint32_t parent_snap_id) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (name.empty() || name.size() > MAX_SNAPSHOT_NAME_LEN ||
      name.find('/') != std::string_view::npos || name.find('\0') != std::string_view::npos) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (parent_snap_id != 0) {
    if (auto p = stat_snapshot(parent_snap_id); !p) {
      return std::unexpected(p.error());
    }
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  // Pick a unique non-zero snapshot ID, scanning forward if the uint32_t cursor wraps.
  std::uint32_t snap_id = m_next_snap_id;
  for (std::uint32_t tries = 0;; ++tries) {
    if (snap_id == 0) {
      snap_id = 1;
    }

    auto exists = stat_snapshot(snap_id);
    if (!exists && exists.error() == FsError::NotFound) {
      break;
    }

    if (!exists) {
      return std::unexpected(exists.error());
    }

    if (tries == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    ++snap_id;
  }

  std::uint64_t next_gen = m_sb.generation + 1;
  // Flush pending refcount deltas into main_root before capturing its pointer.
  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return std::unexpected(r.error());
  }

  SnapshotVal sv{};
  sv.snap_id = snap_id;
  sv.parent_snap_id = parent_snap_id;
  sv.created_gen = next_gen;
  sv.created_extent_gen = m_sb.next_extent_gen;
  sv.created_ns = m_rt.now_ns();
  sv.name_len = static_cast<std::uint32_t>(name.size());
  sv.main_root = m_sb.main_root;
  std::memcpy(sv.name.data(), name.data(), name.size());

  std::array<std::byte, sizeof(ValHeader) + sizeof(SnapshotVal)> encoded{};
  ValHeader vh{.record_version = RECORD_VERSION,
               .val_flags = ValFlags::None,
               .payload_len = sizeof(SnapshotVal)};
  std::memcpy(encoded.data(), &vh, sizeof(vh));
  std::memcpy(encoded.data() + sizeof(vh), &sv, sizeof(sv));

  // snap_root nodes are never snapshot-shared so replaced nodes recycle on checkpoint.
  TreeAllocator alloc{*this, AllocClass::User, /*track_frees=*/true, /*snapshot_aware=*/false};
  auto new_snap_root = m_tree.put(m_sb.snap_root, snapshot_key(snap_id), encoded, next_gen, alloc);
  if (!new_snap_root) {
    return std::unexpected(new_snap_root.error());
  }

  m_sb.snap_root = *new_snap_root;
  m_next_snap_id = snap_id == std::numeric_limits<std::uint32_t>::max() ? 1 : (snap_id + 1);
  ++m_active_snap_count;
  if (sv.created_gen > m_max_snap_gen) {
    m_max_snap_gen = sv.created_gen;
  }

  if (sv.created_extent_gen > m_max_snap_extent_gen) {
    m_max_snap_extent_gen = sv.created_extent_gen;
  }

  m_dirty = true;
  if (auto r = checkpoint_epoch_locked(next_gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto c = tx.commit(); !c) {
    return std::unexpected(c.error());
  }

  return snap_id;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::delete_snapshot(std::uint32_t snap_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto dead_sv = stat_snapshot(snap_id);
  if (!dead_sv) {
    return std::unexpected(dead_sv.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t next_gen = m_sb.generation + 1;
  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return r;
  }

  TreeAllocator alloc{*this, AllocClass::Reclaim, /*track_frees=*/true, /*snapshot_aware=*/false};
  auto new_snap_root = m_tree.erase(m_sb.snap_root, snapshot_key(snap_id), next_gen, alloc);
  if (!new_snap_root) {
    return std::unexpected(new_snap_root.error());
  }

  m_sb.snap_root = *new_snap_root;

  // Collect every block still referenced by the live main_root and all surviving snapshots.
  ExtentMap<Cache> live_blocks{m_cache};
  if (auto r = collect_tree_blocks(m_sb.main_root, live_blocks, nullptr); !r) {
    return r;
  }

  std::uint32_t remaining = 0;
  std::uint64_t max_gen = 0;
  std::uint64_t max_ext_gen = 0;
  FsError scan_err = FsError::Ok;
  if (!m_sb.snap_root.empty()) {
    Key lo = snapshot_key(0);
    Key hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    if (auto r = m_tree.scan_range(
            m_sb.snap_root, lo, hi,
            [&](const Key&, std::span<const std::byte> raw) noexcept {
              auto dec = decode_val(raw);
              if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                scan_err = FsError::CorruptNode;
                return false;
              }

              SnapshotVal sv{};
              std::memcpy(&sv, dec->second.data(), sizeof(sv));
              ++remaining;
              if (sv.created_gen > max_gen) {
                max_gen = sv.created_gen;
              }

              if (sv.created_extent_gen > max_ext_gen) {
                max_ext_gen = sv.created_extent_gen;
              }

              if (auto cr = collect_tree_blocks(sv.main_root, live_blocks, nullptr); !cr) {
                scan_err = cr.error();
                return false;
              }

              return true;
            });
        !r) {
      return r;
    }

    if (scan_err != FsError::Ok) {
      return std::unexpected(scan_err);
    }
  }

  // Gather candidate blocks from the deleted snapshot, pruning subtrees shared with `live_blocks`,
  // then subtract `live_blocks` so partially shared data extents can never be reclaimed.
  ExtentMap<Cache> reclaim_blocks{m_cache};
  if (auto r = collect_tree_blocks(dead_sv->main_root, live_blocks, &reclaim_blocks); !r) {
    return r;
  }

  if (auto r = reclaim_blocks.subtract_from(live_blocks); !r) {
    return r;
  }

  if (reclaim_blocks.total_blocks() > 0) {
    if (auto r = m_deferred_frees.merge_from(reclaim_blocks); !r) {
      return r;
    }
  }

  m_active_snap_count = remaining;
  m_max_snap_gen = max_gen;
  m_max_snap_extent_gen = max_ext_gen;
  m_dirty = true;

  if (auto r = checkpoint_epoch_locked(next_gen); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<SnapshotVal> Volume<Dev, Cache, Rt>::stat_snapshot(std::uint32_t snap_id) noexcept {
  if (!m_mounted || snap_id == 0 || m_sb.snap_root.empty()) {
    return std::unexpected(FsError::NotFound);
  }

  std::array<std::byte, sizeof(ValHeader) + sizeof(SnapshotVal)> raw{};
  auto found = m_tree.get(m_sb.snap_root, snapshot_key(snap_id), raw);
  if (!found) {
    return std::unexpected(found.error());
  }

  auto dec = decode_val(std::span{raw}.first(*found));
  if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
    return std::unexpected(FsError::CorruptNode);
  }

  SnapshotVal sv{};
  std::memcpy(&sv, dec->second.data(), sizeof(sv));
  if (sv.snap_id != snap_id) {
    return std::unexpected(FsError::CorruptNode);
  }

  return sv;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::list_snapshots(Fn&& visitor) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (m_sb.snap_root.empty()) {
    return {};
  }

  Key lo = snapshot_key(0);
  Key hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(m_sb.snap_root, lo, hi,
                                 [&](const Key&, std::span<const std::byte> raw) noexcept {
                                   auto dec = decode_val(raw);
                                   if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                                     scan_err = FsError::CorruptNode;
                                     return false;
                                   }

                                   SnapshotVal sv{};
                                   std::memcpy(&sv, dec->second.data(), sizeof(sv));
                                   return visitor(SnapshotView{
                                       .snap_id = sv.snap_id,
                                       .parent_snap_id = sv.parent_snap_id,
                                       .created_gen = sv.created_gen,
                                       .created_extent_gen = sv.created_extent_gen,
                                       .created_ns = sv.created_ns,
                                       .name = sv.name_view(),
                                   });
                                 });
      !r) {
    return r;
  }

  return scan_err == FsError::Ok ? Result<void>{} : std::unexpected(scan_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::read_in_snapshot(std::uint32_t snap_id,
                                                             std::uint64_t ino,
                                                             std::uint64_t offset,
                                                             std::span<std::byte> out) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return read(ino, offset, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<InodeVal> Volume<Dev, Cache, Rt>::stat_in_snapshot(std::uint32_t snap_id,
                                                          std::uint64_t ino) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return stat(ino);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::lookup_in_snapshot(std::uint32_t snap_id,
                                                                 std::uint64_t dir_ino,
                                                                 std::string_view name) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return lookup(dir_ino, name);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::readdir_in_snapshot(std::uint32_t snap_id,
                                                         std::uint64_t dir_ino,
                                                         std::uint64_t start_seq,
                                                         Fn&& visitor) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return readdir(dir_ino, start_seq, visitor);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::readlink_in_snapshot(std::uint32_t snap_id,
                                                                 std::uint64_t ino,
                                                                 std::span<char> out) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return readlink(ino, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::getxattr_in_snapshot(
    std::uint32_t snap_id, std::uint64_t ino, std::string_view name,
    std::span<std::byte> out) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return getxattr(ino, name, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::listxattr_in_snapshot(std::uint32_t snap_id, std::uint64_t ino,
                                                           Fn&& visitor) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return listxattr(ino, visitor);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::get_acl_in_snapshot(std::uint32_t snap_id,
                                                                std::uint64_t ino,
                                                                std::span<AclEntry> out) noexcept {
  auto sv = stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(sv.error());
  }

  ScopedRootGuard guard{*this, sv->main_root};
  return get_acl(ino, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reflink(std::uint64_t src_ino,
                                             std::uint64_t dst_ino) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto src = read_inode(src_ino);
  if (!src) {
    return std::unexpected(src.error());
  }

  auto dst = read_inode(dst_ino);
  if (!dst) {
    return std::unexpected(dst.error());
  }

  if (!src->is_reg() || !dst->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto m = check_mutable(*dst); !m) {
    return m;
  }

  if (src_ino == dst_ino) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (dst->blocks == 0) {
    if (auto er = erase_main_record(inline_key(dst_ino), gen, AllocClass::User);
        !er && er.error() != FsError::NotFound) {
      return er;
    }
  } else if (auto er = erase_all_extents(dst_ino, gen, AllocClass::User); !er) {
    return er;
  }

  if (src->blocks == 0) {
    if (src->size > 0) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
      auto rec = get_main_record(inline_key(src_ino), buf);
      if (!rec) {
        return std::unexpected(rec.error());
      }

      if (auto r = put_main_record(inline_key(dst_ino), std::span{buf}.first(rec->second), gen,
                                   AllocClass::User);
          !r) {
        return r;
      }
    }
  } else {
    Key lo = extent_key(src_ino, 0, 0);
    Key hi = extent_key(src_ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    FsError clone_err = FsError::Ok;
    if (auto r = m_tree.scan_range(
            m_sb.main_root, lo, hi,
            [&](const Key& k, std::span<const std::byte> raw) noexcept {
              auto dec = decode_val(raw);
              if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                clone_err = FsError::CorruptNode;
                return false;
              }

              ExtentPtr ext{};
              std::memcpy(&ext, dec->second.data(), sizeof(ext));
              if (!erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) &&
                  ext.physical_len > 0) {
                if (auto rc = inc_extent_refcount(ext.physical_lba, ext.physical_len / BLOCK_SIZE);
                    !rc) {
                  clone_err = rc.error();
                  return false;
                }
              }

              Key dst_k = k;
              dst_k.object_id = dst_ino;
              if (auto pr = put_main_record(dst_k, dec->second, gen, AllocClass::User,
                                            dec->first.val_flags);
                  !pr) {
                clone_err = pr.error();
                return false;
              }

              return true;
            });
        !r) {
      return r;
    }

    if (clone_err != FsError::Ok) {
      return std::unexpected(clone_err);
    }
  }

  std::uint64_t now = m_rt.now_ns();
  dst->size = src->size;
  dst->blocks = src->blocks;
  dst->mtime_ns = now;
  dst->ctime_ns = now;
  if (auto r = write_inode(*dst, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
SessionTxSlot<Cache>* Volume<Dev, Cache, Rt>::find_session_tx(std::uint64_t owner_id,
                                                              std::uint64_t tx_id) noexcept {
  SessionTxSlot<Cache>* slot = nullptr;
  if (!m_session_txs.get(tx_id, slot) || slot == nullptr || slot->owner_id != owner_id) {
    return nullptr;
  }

  return slot;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::append_session_op(
    SessionTxSlot<Cache>& slot, const SessionOpHeader& hdr, std::string_view name1,
    std::string_view name2, std::span<const std::byte> payload) noexcept {
  auto n1 = ulib::maths::checked_add(sizeof(hdr), name1.size());
  auto n2 = n1 ? ulib::maths::checked_add(*n1, name2.size()) : std::nullopt;
  auto need = n2 ? ulib::maths::checked_add(*n2, payload.size()) : std::nullopt;
  auto total = need ? ulib::maths::checked_add(slot.used_bytes, *need) : std::nullopt;
  if (!total) [[unlikely]] {
    return std::unexpected(FsError::OutOfBounds);
  }

  if (auto r = slot.ensure_capacity(m_cache, *total); !r) {
    return r;
  }

  std::byte* dst = slot.stage.data() + slot.used_bytes;
  std::memcpy(dst, &hdr, sizeof(hdr));
  dst += sizeof(hdr);
  if (!name1.empty()) {
    std::memcpy(dst, name1.data(), name1.size());
    dst += name1.size();
  }

  if (!name2.empty()) {
    std::memcpy(dst, name2.data(), name2.size());
    dst += name2.size();
  }

  if (!payload.empty()) {
    std::memcpy(dst, payload.data(), payload.size());
  }

  slot.used_bytes = *total;
  ++slot.op_count;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::tx_begin(std::uint64_t owner_id) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  SessionTxSlot<Cache>* slot = alloc_session_tx_slot();
  if (slot == nullptr) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t tx_id = m_next_session_tx_id++;
  if (tx_id == 0) {
    tx_id = m_next_session_tx_id++;
  }

  SessionTxSlot<Cache>* existing = nullptr;
  while (tx_id == 0 || m_session_txs.get(tx_id, existing)) {
    tx_id = m_next_session_tx_id++;
  }

  slot->owner_id = owner_id;
  slot->tx_id = tx_id;
  if (!m_session_txs.insert(tx_id, slot)) [[unlikely]] {
    free_session_tx_slot(slot);
    return std::unexpected(FsError::OutOfMemory);
  }

  return tx_id;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_write(std::uint64_t owner_id, std::uint64_t tx_id,
                                                    std::uint64_t ino, std::uint64_t offset,
                                                    std::span<const std::byte> data) noexcept {
  if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Write;
  hdr.payload_len = static_cast<std::uint32_t>(data.size());
  hdr.arg0 = ino;
  hdr.arg1 = offset;
  return append_session_op(*slot, hdr, {}, {}, data);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_rename(std::uint64_t owner_id, std::uint64_t tx_id,
                                                     std::uint64_t old_dir,
                                                     std::string_view old_name,
                                                     std::uint64_t new_dir,
                                                     std::string_view new_name) noexcept {
  if (old_name.size() > std::numeric_limits<std::uint16_t>::max() ||
      new_name.size() > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NameTooLong);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Rename;
  hdr.name1_len = static_cast<std::uint16_t>(old_name.size());
  hdr.name2_len = static_cast<std::uint16_t>(new_name.size());
  hdr.arg0 = old_dir;
  hdr.arg1 = new_dir;
  return append_session_op(*slot, hdr, old_name, new_name);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_unlink(std::uint64_t owner_id, std::uint64_t tx_id,
                                                     std::uint64_t dir_ino,
                                                     std::string_view name) noexcept {
  if (name.size() > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NameTooLong);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Unlink;
  hdr.name1_len = static_cast<std::uint16_t>(name.size());
  hdr.arg0 = dir_ino;
  return append_session_op(*slot, hdr, name);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_abort(std::uint64_t owner_id,
                                              std::uint64_t tx_id) noexcept {
  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  (void)m_session_txs.erase(tx_id);
  free_session_tx_slot(slot);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::size_t Volume<Dev, Cache, Rt>::tx_rollback_owner(std::uint64_t owner_id) noexcept {
  std::size_t rolled_back = 0;
  while (true) {
    std::optional<std::pair<std::uint64_t, SessionTxSlot<Cache>*>> victim{};
    m_session_txs.range(0, std::numeric_limits<std::uint64_t>::max(),
                        [&](const std::uint64_t& k, SessionTxSlot<Cache>* slot) noexcept {
                          if (slot != nullptr && slot->owner_id == owner_id) {
                            victim = std::pair{k, slot};
                            return false;
                          }

                          return true;
                        });
    if (!victim) {
      break;
    }

    (void)m_session_txs.erase(victim->first);
    free_session_tx_slot(victim->second);
    ++rolled_back;
  }

  return rolled_back;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_commit(std::uint64_t owner_id,
                                               std::uint64_t tx_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  // Detach from m_session_txs before replay so failure or success always frees the slot once.
  (void)m_session_txs.erase(tx_id);

  TxGuard outer_tx{*this};
  if (auto r = outer_tx.begin(); !r) {
    free_session_tx_slot(slot);
    return r;
  }

  std::size_t off = 0;
  Result<void> apply_res{};
  while (off < slot->used_bytes && apply_res) {
    SessionOpHeader hdr{};
    std::memcpy(&hdr, slot->stage.data() + off, sizeof(hdr));
    off += sizeof(hdr);

    std::string_view name1{reinterpret_cast<const char*>(slot->stage.data() + off), hdr.name1_len};
    off += hdr.name1_len;
    std::string_view name2{reinterpret_cast<const char*>(slot->stage.data() + off), hdr.name2_len};
    off += hdr.name2_len;
    std::span<const std::byte> payload{slot->stage.data() + off, hdr.payload_len};
    off += hdr.payload_len;

    switch (hdr.kind) {
      case SessionOpKind::Write: {
        auto r = write(hdr.arg0, hdr.arg1, payload);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Truncate:
        apply_res = truncate(hdr.arg0, hdr.arg1);
        break;
      case SessionOpKind::CreateFile: {
        auto r = create_file(hdr.arg0, name1, hdr.mode_or_uid);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Mkdir: {
        auto r = mkdir(hdr.arg0, name1, hdr.mode_or_uid);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Unlink:
        apply_res = unlink(hdr.arg0, name1);
        break;
      case SessionOpKind::Rmdir:
        apply_res = rmdir(hdr.arg0, name1);
        break;
      case SessionOpKind::Rename:
        apply_res = rename(hdr.arg0, name1, hdr.arg1, name2);
        break;
      case SessionOpKind::Link:
        apply_res = link(hdr.arg0, name1, hdr.arg1);
        break;
      case SessionOpKind::SetXattr:
        apply_res = setxattr(hdr.arg0, name1, payload);
        break;
      case SessionOpKind::RemoveXattr:
        apply_res = removexattr(hdr.arg0, name1);
        break;
      case SessionOpKind::Chmod:
        apply_res = chmod(hdr.arg0, hdr.mode_or_uid);
        break;
      case SessionOpKind::Chown:
        apply_res = chown(hdr.arg0, hdr.mode_or_uid, hdr.gid);
        break;
      case SessionOpKind::Utimens:
        apply_res = utimens(hdr.arg0, hdr.arg1, hdr.arg2);
        break;
    }
  }

  free_session_tx_slot(slot);
  if (!apply_res) {
    return apply_res;
  }

  if (auto c = outer_tx.commit(); !c) {
    return c;
  }

  return fsync();
}
}  // namespace orbis

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::configure_wal_shards() noexcept {
  std::uint32_t total = m_sb.wal_ring_blocks;
  m_active_wal_shards = (total >= WAL_SHARD_COUNT) ? WAL_SHARD_COUNT : 1;
  std::uint32_t per_shard = total / m_active_wal_shards;
  std::uint32_t rem = total % m_active_wal_shards;

  std::uint32_t offset = 0;
  for (std::uint32_t s = 0; s < WAL_SHARD_COUNT; ++s) {
    if (s < m_active_wal_shards) {
      std::uint32_t slots = per_shard + (s < rem ? 1 : 0);
      m_wal_shards[s].start_slot = offset;
      m_wal_shards[s].slot_count = slots;
      m_wal_shards[s].reset_for_epoch(m_sb.uuid, m_sb.generation, s);
      offset += slots;
    } else {
      m_wal_shards[s].start_slot = 0;
      m_wal_shards[s].slot_count = 0;
      m_wal_shards[s].stage.reset();
    }
  }

  m_current_wal_shard = 0;
  m_inode_causal.clear();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::init_wal_shards() noexcept {
  for (std::uint32_t s = 0; s < WAL_SHARD_COUNT; ++s) {
    if (!m_wal_shards[s].stage.init(m_cache)) {
      return false;
    }
  }

  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::record_inode_causal_dep(std::uint64_t ino) noexcept {
  std::uint32_t shard = m_current_wal_shard % m_active_wal_shards;
  CausalDep dep{};
  (void)m_inode_causal.get(ino, dep);
  dep.shard_mask |= (std::uint32_t{1} << shard);
  dep.lsn = m_next_lsn + 1;
  (void)m_inode_causal.insert(ino, dep);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::set_active_wal_shard(std::uint32_t shard_id) noexcept {
  m_current_wal_shard = shard_id % m_active_wal_shards;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<TreePtr> Volume<Dev, Cache, Rt>::build_alloc_tree(const ExtentMap<Cache>& persisted,
                                                         std::uint64_t next_gen) noexcept {
  // alloc_root nodes are never snapshot-shared.
  TreeAllocator alloc{*this, AllocClass::Reclaim, false, /*snapshot_aware=*/false};
  return m_tree.bulk_load_sorted(
      [&](auto&& add_item) noexcept -> Result<void> {
        std::array<FreeExtent, FREE_EXTENTS_PER_RECORD> chunk{};
        std::size_t fill = 0;
        std::uint64_t chunk_no = 0;
        Result<void> err{};

        persisted.for_each([&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
          chunk[fill++] = FreeExtent{lba, count};
          if (fill == FREE_EXTENTS_PER_RECORD) {
            auto bytes = std::as_bytes(std::span{chunk.data(), fill});
            if (auto r = add_item(free_extent_key(chunk_no++), bytes); !r) {
              err = r;
              return false;
            }

            fill = 0;
          }

          return true;
        });
        if (!err) {
          return err;
        }

        if (fill > 0) {
          auto bytes = std::as_bytes(std::span{chunk.data(), fill});
          return add_item(free_extent_key(chunk_no++), bytes);
        }

        return {};
      },
      next_gen, alloc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::load_alloc_tree() noexcept {
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  if (m_sb.alloc_root.empty()) {
    return {};
  }

  FsError load_err = FsError::Ok;
  Key lo = free_extent_key(0);
  Key hi = free_extent_key(std::numeric_limits<std::uint64_t>::max());
  auto r = m_tree.scan_range(
      m_sb.alloc_root, lo, hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
        if (raw.empty() || (raw.size() % sizeof(FreeExtent)) != 0) {
          load_err = FsError::CorruptNode;
          return false;
        }

        std::size_t n = raw.size() / sizeof(FreeExtent);
        for (std::size_t i = 0; i < n; ++i) {
          FreeExtent ext{};
          std::memcpy(&ext, raw.data() + i * sizeof(FreeExtent), sizeof(ext));
          if (ext.lba == 0 || ext.count == 0 || ext.lba >= m_total_blocks ||
              ext.count > m_total_blocks - ext.lba) {
            load_err = FsError::CorruptNode;
            return false;
          }

          if (auto ins = m_reusable_frees.insert(ext.lba, ext.count); !ins) {
            load_err = ins.error();
            return false;
          }
        }

        return true;
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (load_err != FsError::Ok) {
    return std::unexpected(load_err);
  }

  return m_tree.for_each_node(m_sb.alloc_root,
                              [this](std::uint64_t lba, std::uint64_t) noexcept -> Result<void> {
                                return m_reusable_frees.carve(lba, 1);
                              });
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::replay_wal_ring() noexcept {
  if (m_sb.wal_ring_blocks == 0) {
    return false;
  }

  configure_wal_shards();

  AlignedPage<Cache> frame_page{m_cache, BLOCK_SIZE};
  if (!frame_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  struct ValidFrameRef {
    std::uint64_t global_lsn{0};
    std::uint64_t block_lba{0};
    std::uint32_t shard_id{0};
  };

  std::size_t max_frames = m_sb.wal_ring_blocks;
  AlignedPage<Cache> refs_page{m_cache, max_frames * sizeof(ValidFrameRef)};
  if (!refs_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto* refs = reinterpret_cast<ValidFrameRef*>(refs_page.data());
  std::size_t ref_count = 0;
  std::uint64_t max_lsn = m_sb.last_global_lsn;

  // Pass 1: validate each shard's hash-chained prefix independently.
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    WalShard<Cache>& ws = m_wal_shards[s];
    Checksum128 expected_prev = compute_wal_shard_seed(m_sb.uuid, m_sb.generation, s);
    std::uint64_t shard_last_lsn = m_sb.last_global_lsn;

    for (std::uint32_t slot = 0; slot < ws.slot_count; ++slot) {
      std::uint64_t lba = m_sb.wal_ring_start_lba + ws.start_slot + slot;
      if (!read_block_direct(lba, frame_page.span())) {
        break;
      }

      WalFrameHeader hdr{};
      std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
      if (hdr.magic != WAL_MAGIC || hdr.epoch_gen != m_sb.generation || hdr.shard_id != s ||
          hdr.payload_bytes > BLOCK_SIZE - sizeof(WalFrameHeader) ||
          hdr.global_lsn <= shard_last_lsn || hdr.prev_frame_hash != expected_prev ||
          !erebus::has_flag(hdr.tx_flags(), WalFlags::Commit)) {
        break;
      }

      auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
      if (compute_wal_frame_checksum(hdr, payload) != hdr.frame_checksum) {
        break;
      }

      std::size_t off = 0;
      std::uint32_t count = 0;
      bool frame_ok = true;
      while (off < payload.size()) {
        if (payload.size() - off < sizeof(WalRecordHeader)) {
          frame_ok = false;
          break;
        }

        WalRecordHeader rh{};
        std::memcpy(&rh, payload.data() + off, sizeof(rh));
        off += sizeof(rh);
        if (rh.op == WalRecordOp::Put) {
          if (rh.val_len > payload.size() - off ||
              rh.val_len > CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES) {
            frame_ok = false;
            break;
          }

          off += rh.val_len;
        } else if (rh.op != WalRecordOp::Erase || rh.val_len != 0) {
          frame_ok = false;
          break;
        }

        ++count;
      }

      if (!frame_ok || count != hdr.record_count()) {
        break;
      }

      if (m_read_only) {
        return std::unexpected(FsError::ReadOnlyVolume);
      }

      refs[ref_count++] = ValidFrameRef{
          .global_lsn = hdr.global_lsn,
          .block_lba = lba,
          .shard_id = s,
      };
      shard_last_lsn = hdr.global_lsn;
      expected_prev = hdr.frame_checksum;
      if (hdr.global_lsn > max_lsn) {
        max_lsn = hdr.global_lsn;
      }
    }

    ws.last_hash = expected_prev;
    ws.last_lsn = shard_last_lsn;
  }

  if (ref_count == 0) {
    m_next_lsn = m_sb.last_global_lsn;
    return false;
  }

  std::sort(refs, refs + ref_count, [](const ValidFrameRef& a, const ValidFrameRef& b) noexcept {
    return a.global_lsn < b.global_lsn;
  });

  // Reserve referenced extent blocks, extent generations, and inode IDs before B-tree writes.
  auto slots = superblock_slot_lbas(m_total_blocks);
  for (std::size_t i = 0; i < ref_count; ++i) {
    if (auto r = read_block_direct(refs[i].block_lba, frame_page.span()); !r) {
      return std::unexpected(r.error());
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
    auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);

    std::size_t off = 0;
    while (off < payload.size()) {
      WalRecordHeader rh{};
      std::memcpy(&rh, payload.data() + off, sizeof(rh));
      off += sizeof(rh);
      if (rh.op != WalRecordOp::Put) {
        continue;
      }

      auto val = payload.subspan(off, rh.val_len);
      off += rh.val_len;

      if (rh.key.record_type == RecordType::Extent) {
        if (auto dec = decode_val(val); dec && dec->second.size() == sizeof(ExtentPtr)) {
          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (!erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) &&
              ext.physical_len > 0) {
            std::uint64_t ext_blocks = ext.physical_len / BLOCK_SIZE;
            if (auto cr = m_reusable_frees.carve(ext.physical_lba, ext_blocks); !cr) {
              return std::unexpected(cr.error());
            }

            std::uint64_t end = ext.physical_lba + ext_blocks;
            if (end == slots[1]) {
              end = slots[1] + 1;
            }

            if (end > m_sb.next_alloc_lba) {
              m_sb.next_alloc_lba = end;
            }
          }

          if (ext.generation >= m_sb.next_extent_gen) {
            m_sb.next_extent_gen = ext.generation + 1;
          }
        }
      } else if (rh.key.record_type == RecordType::Inode &&
                 rh.key.object_id >= m_sb.next_object_id) {
        m_sb.next_object_id = rh.key.object_id + 1;
      }
    }
  }

  // Pass 2: replay merged frames strictly in global_lsn order.
  TreeAllocator alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/true};
  for (std::size_t i = 0; i < ref_count; ++i) {
    if (auto r = read_block_direct(refs[i].block_lba, frame_page.span()); !r) {
      return std::unexpected(r.error());
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
    auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);

    std::size_t off = 0;
    while (off < payload.size()) {
      WalRecordHeader rh{};
      std::memcpy(&rh, payload.data() + off, sizeof(rh));
      off += sizeof(rh);
      if (rh.op == WalRecordOp::Put) {
        auto val = payload.subspan(off, rh.val_len);
        off += rh.val_len;
        auto root = m_tree.put(m_sb.main_root, rh.key, val, m_sb.generation + 1, alloc);
        if (!root) {
          return std::unexpected(root.error());
        }

        m_sb.main_root = *root;
      } else {
        auto root = m_tree.erase(m_sb.main_root, rh.key, m_sb.generation + 1, alloc);
        if (root) {
          m_sb.main_root = *root;
        } else if (root.error() != FsError::NotFound) {
          return std::unexpected(root.error());
        }
      }
    }
  }

  m_next_lsn = max_lsn;
  m_dirty = true;
  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::validate_superblock_geometry(
    const SuperBlock& sb) const noexcept {
  if (sb.generation == 0 || sb.total_sectors != m_total_blocks ||
      sb.next_object_id < FIRST_USER_INODE_ID || sb.wal_ring_blocks == 0) {
    return false;
  }

  auto slots = superblock_slot_lbas(m_total_blocks);
  auto wal_end = ulib::maths::checked_add(sb.wal_ring_start_lba, std::uint64_t{sb.wal_ring_blocks});
  if (sb.wal_ring_start_lba != SB_SLOT0_LBA + 1 || !wal_end || *wal_end >= slots[1] ||
      sb.next_alloc_lba < *wal_end || sb.next_alloc_lba > slots[2]) {
    return false;
  }

  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::format(const FormatOptions& opts) noexcept {
  auto spb = sectors_per_block();
  if (!spb) [[unlikely]] {
    return std::unexpected(spb.error());
  }

  m_total_blocks = m_dev.total_sectors() / *spb;
  if (m_total_blocks < MIN_VOLUME_BLOCKS) {
    return std::unexpected(FsError::NoSpace);
  }

  m_block_cache.reset();
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  m_tx_allocs.reset();
  m_open_refs.clear();
  m_inode_causal.clear();
  m_refcounts.clear();
  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  m_next_snap_id = 1;
  m_active_snap_count = 0;
  m_max_snap_gen = 0;
  m_max_snap_extent_gen = 0;
  clear_session_txs();
  m_tx_depth = 0;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t seg_bytes = std::clamp(opts.segment_bytes, MIN_SEGMENT_BYTES, MAX_SEGMENT_BYTES);
  std::uint64_t seg_blocks = seg_bytes / BLOCK_SIZE;
  std::uint32_t wal_blocks = default_wal_ring_blocks(m_total_blocks);

  m_sb = SuperBlock{};
  m_sb.magic = SUPERBLOCK_MAGIC;
  m_sb.version = FORMAT_VERSION;
  m_sb.sector_size = BLOCK_SIZE;
  m_sb.segment_size_mib = static_cast<std::uint32_t>(seg_bytes / (1024 * 1024));
  m_sb.node_size_bytes = BLOCK_SIZE;
  m_rt.fill_random(m_sb.uuid);
  m_rt.fill_random(std::as_writable_bytes(std::span{m_sb.hash_seed}));
  m_sb.generation = 1;
  m_sb.last_global_lsn = 0;
  m_sb.total_sectors = m_total_blocks;
  m_sb.segment_sectors = seg_blocks;
  m_sb.total_segments = std::max<std::uint64_t>(1, m_total_blocks / seg_blocks);
  m_sb.reserved_meta_segs = std::max<std::uint64_t>(
      1, (m_sb.total_segments * std::clamp(opts.reserved_meta_percent, 3u, 5u)) / 100);
  m_sb.next_object_id = FIRST_USER_INODE_ID;
  m_sb.wal_ring_start_lba = SB_SLOT0_LBA + 1;
  m_sb.wal_ring_blocks = wal_blocks;
  m_sb.next_alloc_lba = first_data_lba(m_sb.wal_ring_start_lba, wal_blocks);
  m_sb.next_extent_gen = 1;
  m_sb.compat_flags = static_cast<std::uint64_t>(CompatFlags::DirSeqIndex | CompatFlags::WalV1);
  m_sb.ro_compat_flags = static_cast<std::uint64_t>(RoCompatFlags::None);
  m_sb.incompat_flags = static_cast<std::uint64_t>(
      IncompatFlags::Blake3Checksums | IncompatFlags::InlineData | IncompatFlags::ShadowExtents);
  m_sb.default_csum_algo = CsumAlgo::Blake3;
  m_sb.default_enc_algo = EncAlgo::None;

  std::size_t lbl_len = std::min(opts.label.size(), m_sb.label.size() - 1);
  std::memcpy(m_sb.label.data(), opts.label.data(), lbl_len);
  m_sb.label[lbl_len] = '\0';

  m_reserved_blocks = compute_reserved_blocks(m_total_blocks, opts.reserved_meta_percent);
  configure_wal_shards();

  TreeAllocator alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
  auto empty_root = m_tree.create_empty_root(m_sb.generation, alloc);
  if (!empty_root) {
    return std::unexpected(empty_root.error());
  }

  m_sb.main_root = *empty_root;

  auto empty_alloc = m_tree.create_empty_root(m_sb.generation, alloc);
  if (!empty_alloc) {
    return std::unexpected(empty_alloc.error());
  }

  m_sb.alloc_root = *empty_alloc;

  std::uint64_t now = m_rt.now_ns();
  InodeVal root_ino{};
  root_ino.object_id = ROOT_INODE_ID;
  root_ino.mode = MODE_IFDIR | 0755u;
  root_ino.nlink = 2;
  root_ino.atime_ns = now;
  root_ino.mtime_ns = now;
  root_ino.ctime_ns = now;
  root_ino.crtime_ns = now;
  root_ino.next_dir_seq = 1;

  auto r = put_main_record(inode_key(ROOT_INODE_ID), std::as_bytes(std::span{&root_ino, 1}),
                           m_sb.generation, AllocClass::Reclaim, ValFlags::None, false);
  if (!r) {
    return r;
  }

  AlignedPage<Cache> zero_page{m_cache};
  if (!zero_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  zero_page.zero();
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    r = write_block(m_sb.wal_ring_start_lba + m_wal_shards[s].start_slot, zero_page.span(), false);
    if (!r) {
      return r;
    }
  }

  if (r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (r = m_dev.flush(); !r) {
    return r;
  }

  m_sb.free_block_count = total_free_blocks();
  m_sb.sb_checksum = compute_superblock_checksum(m_sb);
  AlignedPage<Cache> sb_page{m_cache};
  if (!sb_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(sb_page.data(), &m_sb, sizeof(m_sb));
  for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
    if (auto wr = write_block(slot_lba, sb_page.span(), true); !wr) {
      return wr;
    }
  }

  m_next_lsn = 0;
  configure_wal_shards();
  m_mounted = true;
  m_read_only = false;
  m_dirty = false;
  return m_dev.flush();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::mount() noexcept {
  auto spb = sectors_per_block();
  if (!spb) [[unlikely]] {
    return std::unexpected(spb.error());
  }

  m_total_blocks = m_dev.total_sectors() / *spb;
  if (m_total_blocks < MIN_VOLUME_BLOCKS) {
    return std::unexpected(FsError::CorruptSuperblock);
  }

  m_block_cache.reset();
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  m_tx_allocs.reset();
  m_open_refs.clear();
  m_inode_causal.clear();
  m_refcounts.clear();
  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  m_next_snap_id = 1;
  m_active_snap_count = 0;
  m_max_snap_gen = 0;
  m_max_snap_extent_gen = 0;
  clear_session_txs();
  m_tx_depth = 0;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::array<SuperBlock, 3> candidates{};
  std::size_t cand_count = 0;
  for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
    if (!read_block_direct(slot_lba, page.span())) {
      continue;
    }

    SuperBlock cand{};
    std::memcpy(&cand, page.data(), sizeof(cand));
    if (!verify_superblock_checksum(cand)) {
      continue;
    }

    auto geom_ok = validate_superblock_geometry(cand);
    if (!geom_ok || !*geom_ok) {
      continue;
    }

    candidates[cand_count++] = cand;
  }

  if (cand_count == 0) {
    return std::unexpected(FsError::CorruptSuperblock);
  }

  std::sort(candidates.begin(), candidates.begin() + cand_count,
            [](const SuperBlock& a, const SuperBlock& b) noexcept {
              return a.generation > b.generation;
            });

  bool mounted_ok = false;
  FsError last_err = FsError::CorruptSuperblock;

  for (std::size_t i = 0; i < cand_count; ++i) {
    SuperBlock& cand = candidates[i];
    auto incompat = static_cast<IncompatFlags>(cand.incompat_flags);
    if ((incompat & ~SUPPORTED_INCOMPAT_FLAGS) != IncompatFlags::None) {
      return std::unexpected(FsError::IncompatibleFeature);
    }

    m_block_cache.reset();
    m_sb = cand;
    m_read_only = (static_cast<RoCompatFlags>(cand.ro_compat_flags) & ~SUPPORTED_RO_COMPAT_FLAGS) !=
                  RoCompatFlags::None;
    m_reserved_blocks = compute_reserved_blocks(m_total_blocks, 4);

    auto root_ino = read_inode(ROOT_INODE_ID);
    if (!root_ino || !root_ino->is_dir()) {
      last_err = root_ino ? FsError::CorruptNode : root_ino.error();
      continue;
    }

    auto al = load_alloc_tree();
    if (!al) {
      last_err = al.error();
      continue;
    }

    auto rs = load_refcounts_and_snapshots();
    if (!rs) {
      last_err = rs.error();
      continue;
    }

    mounted_ok = true;
    break;
  }

  if (!mounted_ok) {
    return std::unexpected(last_err);
  }

  m_mounted = true;
  m_dirty = false;

  auto replayed = replay_wal_ring();
  if (!replayed) {
    m_mounted = false;
    return std::unexpected(replayed.error());
  }

  if (*replayed) {
    if (auto rs = load_refcounts_and_snapshots(); !rs) {
      m_mounted = false;
      return rs;
    }
  }

  std::size_t reclaimed = 0;
  if (!m_read_only) {
    auto rec = reclaim_orphans();
    if (!rec) {
      m_mounted = false;
      return std::unexpected(rec.error());
    }

    reclaimed = *rec;
  }

  if (*replayed || reclaimed > 0) {
    if (auto s = sync(); !s) {
      m_mounted = false;
      return s;
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::flush_wal_shard(std::uint32_t shard_id) noexcept {
  std::uint32_t s = shard_id % m_active_wal_shards;
  WalShard<Cache>& ws = m_wal_shards[s];
  if (ws.stage.count == 0 && !ws.stage.overflowed) {
    return {};
  }

  if (ws.stage.overflowed || ws.write_cursor >= ws.slot_count) {
    return sync();
  }

  if (auto r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  AlignedPage<Cache> frame{m_cache, BLOCK_SIZE};
  if (!frame.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  frame.zero();

  WalFrameHeader hdr{};
  hdr.magic = WAL_MAGIC;
  hdr.payload_bytes = static_cast<std::uint32_t>(ws.stage.bytes);
  hdr.global_lsn = m_next_lsn + 1;
  hdr.epoch_gen = m_sb.generation;
  hdr.shard_id = s;
  hdr.tx_flags_and_count = WalFrameHeader::pack_flags_and_count(WalFlags::Commit, ws.stage.count);
  hdr.prev_frame_hash = ws.last_hash;

  auto payload_src = ws.stage.buf.span().first(ws.stage.bytes);
  hdr.frame_checksum = compute_wal_frame_checksum(hdr, payload_src);
  std::memcpy(frame.data(), &hdr, sizeof(WalFrameHeader));
  if (ws.stage.bytes > 0) {
    std::memcpy(frame.data() + sizeof(WalFrameHeader), payload_src.data(), ws.stage.bytes);
  }

  std::uint64_t target_lba = m_sb.wal_ring_start_lba + ws.start_slot + ws.write_cursor;
  if (auto r = write_block(target_lba, frame.span(), /*fua=*/true); !r) {
    return r;
  }

  m_next_lsn = hdr.global_lsn;
  ws.last_lsn = hdr.global_lsn;
  ws.last_hash = hdr.frame_checksum;
  ++ws.write_cursor;
  ws.stage.reset();
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsync_inode(std::uint64_t ino,
                                                 std::uint32_t shard_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  std::uint32_t target = shard_id % m_active_wal_shards;
  CausalDep dep{};
  if (m_inode_causal.get(ino, dep)) {
    for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
      if (s == target || (dep.shard_mask & (std::uint32_t{1} << s)) == 0) {
        continue;
      }

      if (auto r = flush_wal_shard(s); !r) {
        return r;
      }

      if (!m_dirty) {
        return {};
      }
    }
  }

  return flush_wal_shard(target);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsync() noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  bool any_staged = false;
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    if (m_wal_shards[s].stage.overflowed ||
        m_wal_shards[s].write_cursor >= m_wal_shards[s].slot_count) {
      return sync();
    }

    if (m_wal_shards[s].stage.count > 0) {
      any_staged = true;
    }
  }

  if (!any_staged) {
    return sync();
  }

  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    if (auto r = flush_wal_shard(s); !r) {
      return r;
    }

    if (!m_dirty) {
      return {};
    }
  }

  return {};
}

// Seals epoch `next_gen`: flushes refcounts, rebuilds alloc_root, flushes dirty data, commits
// superblock with FUA, and only then invalidates/discards deferred blocks.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::checkpoint_epoch_locked(std::uint64_t next_gen) noexcept {
  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return r;
  }

  // Quarantine old alloc_root nodes as non-snapshot-shared so they recycle after SB FUA.
  if (!m_sb.alloc_root.empty()) {
    auto walked = m_tree.for_each_node(
        m_sb.alloc_root, [this](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
          return free_blocks(lba, 1, gen, /*committed_data=*/true, /*snapshot_aware=*/false);
        });
    if (!walked) {
      return walked;
    }
  }

  ExtentMap<Cache> persisted_frees{m_cache};
  if (auto r = persisted_frees.clone_from(m_reusable_frees); !r) {
    return r;
  }

  if (auto r = persisted_frees.merge_from(m_deferred_frees); !r) {
    return r;
  }

  if (auto r = persisted_frees.merge_from(m_tx_frees); !r) {
    return r;
  }

  auto new_alloc_root = build_alloc_tree(persisted_frees, next_gen);
  if (!new_alloc_root) {
    return std::unexpected(new_alloc_root.error());
  }

  // Build post-commit reusable set BEFORE committing SB G+1 so nothing after FUA can fail.
  ExtentMap<Cache> post_sync_reusable{m_cache};
  if (auto r = post_sync_reusable.clone_from(m_reusable_frees); !r) {
    return r;
  }

  if (auto r = post_sync_reusable.merge_from(m_deferred_frees); !r) {
    return r;
  }

  if (auto r = post_sync_reusable.merge_from(m_tx_frees); !r) {
    return r;
  }

  if (auto r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  SuperBlock next_sb = m_sb;
  next_sb.generation = next_gen;
  next_sb.alloc_root = *new_alloc_root;
  next_sb.last_global_lsn = m_next_lsn;
  next_sb.wal_head_lsn = m_next_lsn;
  next_sb.free_block_count = bump_free_blocks() + post_sync_reusable.total_blocks();
  next_sb.sb_checksum = compute_superblock_checksum(next_sb);

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(page.data(), &next_sb, sizeof(next_sb));

  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t target_slot = slots[next_sb.generation % 3];
  if (auto r = write_block(target_slot, page.span(), true); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  m_sb = next_sb;
  m_deferred_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    discard_range_best_effort(lba, count);
    return true;
  });
  m_tx_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    return true;
  });

  m_reusable_frees = std::move(post_sync_reusable);
  m_deferred_frees.reset();
  m_tx_frees.reset();

  configure_wal_shards();
  m_dirty = false;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::sync() noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  if (auto r = checkpoint_epoch_locked(m_sb.generation + 1); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck() noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (!m_read_only) {
    if (auto r = m_block_cache.flush_dirty(); !r) {
      return r;
    }
  }

  auto r = m_tree.verify_tree(m_sb.main_root, /*bypass_cache=*/true);
  if (!r) {
    return r;
  }

  if (!m_sb.alloc_root.empty()) {
    if (r = m_tree.verify_tree(m_sb.alloc_root, /*bypass_cache=*/true); !r) {
      return r;
    }
  }

  if (!m_sb.snap_root.empty()) {
    if (r = m_tree.verify_tree(m_sb.snap_root, /*bypass_cache=*/true); !r) {
      return r;
    }

    Key sn_lo = snapshot_key(0);
    Key sn_hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    FsError snap_err = FsError::Ok;
    r = m_tree.scan_range(
        m_sb.snap_root, sn_lo, sn_hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
            snap_err = FsError::CorruptNode;
            return false;
          }

          SnapshotVal sv{};
          std::memcpy(&sv, dec->second.data(), sizeof(sv));
          if (sv.snap_id == 0 || sv.snap_id != k.snapshot_id || sv.name_len == 0 ||
              sv.name_len > MAX_SNAPSHOT_NAME_LEN) {
            snap_err = FsError::CorruptNode;
            return false;
          }

          if (auto vr = m_tree.verify_tree(sv.main_root, /*bypass_cache=*/true); !vr) {
            snap_err = vr.error();
            return false;
          }

          return true;
        });
    if (!r) {
      return r;
    }

    if (snap_err != FsError::Ok) {
      return std::unexpected(snap_err);
    }
  }

  auto root_ino = read_inode(ROOT_INODE_ID);
  if (!root_ino) {
    return std::unexpected(root_ino.error());
  }

  if (!root_ino->is_dir()) {
    return std::unexpected(FsError::CorruptNode);
  }

  FsError orphan_err = FsError::Ok;
  Key lo = orphan_key(0);
  Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());
  r = m_tree.scan_range(m_sb.main_root, lo, hi,
                        [&](const Key& k, std::span<const std::byte> raw) noexcept {
                          auto dec = decode_val(raw);
                          if (!dec || dec->second.size() != sizeof(OrphanVal)) {
                            orphan_err = FsError::CorruptNode;
                            return false;
                          }

                          OrphanVal ov{};
                          std::memcpy(&ov, dec->second.data(), sizeof(ov));
                          if (ov.inode_id != k.offset_or_hash) {
                            orphan_err = FsError::CorruptNode;
                            return false;
                          }

                          auto ino = read_inode(ov.inode_id);
                          if (!ino || ino->nlink != 0) {
                            orphan_err = ino ? FsError::CorruptNode : ino.error();
                            return false;
                          }

                          return true;
                        });
  if (!r) {
    return r;
  }

  if (orphan_err != FsError::Ok) {
    return std::unexpected(orphan_err);
  }

  return {};
}
}  // namespace orbis

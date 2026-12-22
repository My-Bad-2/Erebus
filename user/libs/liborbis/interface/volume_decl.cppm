export module erebus.orbis:volume_decl;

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
export import :lz4;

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
      if (m_vol.m_tx_depth == 0) {
        if (m_vol.m_dirty && !m_vol.m_dirty_timer_armed) {
          m_vol.m_dirty_since_ns = m_vol.m_rt.now_ns();
          m_vol.m_dirty_timer_armed = true;
        }

        // Best-effort post-commit writeback throttle and memory-pressure response.
        (void)m_vol.maybe_throttle_writeback();
      }

      return {};
    }

    ~TxGuard() noexcept {
      if (!m_snap.valid || m_committed) {
        return;
      }

      if (m_snap.tx_id != 0) {
        m_vol.m_block_cache.abort_tx(m_snap.tx_id);
      }

      // Preserve monotonic next_extent_gen across rollbacks so AEAD nonces are never reused.
      std::uint64_t high_ext_gen = m_vol.m_sb.next_extent_gen;
      m_vol.m_sb = m_snap.sb;
      if (high_ext_gen > m_vol.m_sb.next_extent_gen) {
        m_vol.m_sb.next_extent_gen = high_ext_gen;
      }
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
  VolumeKey m_smk{};
  std::uint32_t m_tx_depth{0};
  bool m_mounted{false};
  bool m_read_only{false};
  bool m_dirty{false};
  bool m_unlocked{false};

  // R6 Dirty-epoch writeback throttler & memory-pressure bell
  DirtyThrottlePolicy m_throttle_policy{};
  std::uint64_t m_dirty_since_ns{0};
  std::uint64_t m_throttled_flushes{0};
  std::uint64_t m_throttled_syncs{0};
  std::uint64_t m_pressure_reclaims{0};
  bool m_dirty_timer_armed{false};
  bool m_in_throttle{false};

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

  [[nodiscard]] std::array<std::byte, 24> build_smk_wrap_aad(
      std::uint32_t version, std::uint32_t key_epoch) const noexcept;
  [[nodiscard]] VolumeKey derive_inode_key(std::uint64_t ino) const noexcept;
  [[nodiscard]] ulib::crypto::xchacha20_poly1305::Nonce derive_extent_nonce(
      std::uint64_t ino, std::uint64_t logical_offset, std::uint64_t ext_gen) const noexcept;
  [[nodiscard]] std::array<std::byte, 58> build_extent_aad(std::uint64_t ino,
                                                           std::uint64_t logical_offset,
                                                           const ExtentPtr& ext,
                                                           ValFlags flags) const noexcept;

  [[nodiscard]] Result<std::pair<ExtentPtr, ValFlags>> write_transformed_extent(
      std::uint64_t ino, std::uint64_t logical_offset, std::span<const std::byte> plaintext,
      AllocClass cls) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_range(std::uint64_t ino,
                                                          std::uint64_t ext_start_off,
                                                          const ExtentPtr& ext, ValFlags flags,
                                                          std::uint64_t byte_off_in_ext,
                                                          std::span<std::byte> out) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_slice(
      std::uint64_t ino, std::uint64_t ext_start_off, const ExtentPtr& ext, ValFlags flags,
      std::uint64_t rel_blk_idx, std::size_t in_blk, std::span<std::byte> out) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_block(std::uint64_t ino,
                                                          std::uint64_t ext_start_off,
                                                          const ExtentPtr& ext, ValFlags flags,
                                                          std::uint64_t rel_blk_idx,
                                                          std::span<std::byte> out_block) noexcept;

  [[nodiscard]] Result<Checksum256> compute_verity_root(std::uint64_t ino,
                                                        std::uint64_t file_size) noexcept;

  [[nodiscard]] Result<PressureReclaimStats> handle_memory_pressure_locked(
      MemoryPressure level) noexcept;
  [[nodiscard]] Result<void> maybe_throttle_writeback() noexcept;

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

  ~Volume() noexcept {
    lock_volume();
    clear_session_txs();
  }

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

  [[nodiscard]] bool is_encrypted() const noexcept {
    return m_sb.default_enc_algo != EncAlgo::None;
  }

  [[nodiscard]] bool is_unlocked() const noexcept { return !is_encrypted() || m_unlocked; }
  [[nodiscard]] VolumePolicyFlags policy_flags() const noexcept { return m_sb.crypto.policy_flags; }

  [[nodiscard]] CompressionCodec default_compression() const noexcept {
    return m_sb.crypto.default_compression;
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

  [[nodiscard]] Result<void> unlock_volume(VolumeKeyView kek) noexcept;
  void lock_volume() noexcept;
  [[nodiscard]] Result<void> set_volume_compression(CompressionCodec codec) noexcept;
  [[nodiscard]] Result<void> set_strict_confidential(bool enabled) noexcept;

  [[nodiscard]] static constexpr Key verity_key(std::uint64_t ino) noexcept {
    return Key{ino, VERITY_POLICY_OFFSET, 0, 0, RecordType::Policy, KeyFlags::None};
  }

  [[nodiscard]] Result<Checksum256> enable_verity(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<FsVerityDescriptor> read_verity_descriptor(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<Checksum256> measure_verity(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<void> verify_verity(std::uint64_t ino) noexcept;

  void set_dirty_throttle_policy(const DirtyThrottlePolicy& policy) noexcept {
    DirtyThrottlePolicy clean = policy;
    if (clean.enabled) {
      clean.soft_dirty_percent = std::clamp<std::uint8_t>(clean.soft_dirty_percent, 1, 100);
      clean.hard_dirty_percent =
          std::clamp<std::uint8_t>(clean.hard_dirty_percent, clean.soft_dirty_percent, 100);
    }

    m_throttle_policy = clean;
  }

  [[nodiscard]] const DirtyThrottlePolicy& dirty_throttle_policy() const noexcept {
    return m_throttle_policy;
  }

  [[nodiscard]] WritebackStats writeback_stats() const noexcept {
    return WritebackStats{
        .dirty_since_ns = m_dirty_since_ns,
        .throttled_flushes = m_throttled_flushes,
        .throttled_syncs = m_throttled_syncs,
        .pressure_reclaims = m_pressure_reclaims,
    };
  }

  [[nodiscard]] Result<PressureReclaimStats> handle_memory_pressure(MemoryPressure level) noexcept;
  [[nodiscard]] Result<PressureReclaimStats> poll_memory_pressure() noexcept;
};
}  // namespace orbis

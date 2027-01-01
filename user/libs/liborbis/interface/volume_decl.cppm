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
  static constexpr std::size_t RMAP_ENTRIES_PER_RECORD = 120;

  static_assert(FREE_EXTENTS_PER_RECORD * sizeof(FreeExtent) <=
                CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES);
  static_assert(sizeof(XattrValHeader) + MAX_XATTR_NAME_LEN + MAX_XATTR_VALUE_BYTES <=
                MAX_INLINE_DATA_BYTES);
  static_assert(RMAP_ENTRIES_PER_RECORD * sizeof(RmapDiskEntry) <=
                CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES);

  enum class AllocClass : std::uint8_t {
    User = 0,
    Reclaim = 1,
  };

  static_assert(WAL_SHARD_COUNT <= 32, "CausalDep::shard_mask requires WAL_SHARD_COUNT <= 32");

  struct CausalDep {
    std::uint32_t shard_mask{0};
    std::uint64_t lsn{0};
  };

  struct SecondaryAllocSlot {
    std::uint16_t device_id{0};
    std::uint64_t next_alloc_lba{1};  // LBA 0 is reserved as the unallocated sentinel.
    ExtentMap<Cache> reusable_frees;
    ExtentMap<Cache> deferred_frees;

    SecondaryAllocSlot(std::uint16_t id, Cache& cache) noexcept
        : device_id{id}, reusable_frees{cache}, deferred_frees{cache} {}
  };

  using SecondaryAllocMap = ulib::BPlusTree<std::uint16_t, SecondaryAllocSlot*, 64,
                                            PageCacheAllocator<Cache>, ulib::NoLock>;

  struct SecondaryExtentSets {
    using MapTree = ulib::BPlusTree<std::uint16_t, ExtentMap<Cache>*, 64, PageCacheAllocator<Cache>,
                                    ulib::NoLock>;

    Cache& cache;
    MapTree maps;

    explicit SecondaryExtentSets(Cache& c) noexcept
        : cache{c}, maps{PageCacheAllocator<Cache>{c}} {}

    SecondaryExtentSets(const SecondaryExtentSets&) = delete;
    SecondaryExtentSets& operator=(const SecondaryExtentSets&) = delete;

    ~SecondaryExtentSets() noexcept {
      maps.range(0, std::numeric_limits<std::uint16_t>::max(),
                 [this](const std::uint16_t&, ExtentMap<Cache>* m) noexcept {
                   if (m != nullptr) {
                     m->~ExtentMap<Cache>();
                     cache.free_aligned(reinterpret_cast<std::byte*>(m), sizeof(ExtentMap<Cache>));
                   }

                   return true;
                 });
      maps.clear();
    }

    [[nodiscard]] ExtentMap<Cache>* find(std::uint16_t dev_id) const noexcept {
      ExtentMap<Cache>* m = nullptr;
      return (maps.get(dev_id, m) && m != nullptr) ? m : nullptr;
    }

    [[nodiscard]] Result<ExtentMap<Cache>*> get_or_create(std::uint16_t dev_id) noexcept {
      if (ExtentMap<Cache>* existing = find(dev_id); existing != nullptr) {
        return existing;
      }

      std::byte* raw = cache.alloc_aligned(sizeof(ExtentMap<Cache>));
      if (raw == nullptr) [[unlikely]] {
        return std::unexpected(FsError::OutOfMemory);
      }

      auto* m = new (raw) ExtentMap<Cache>{cache};
      if (!maps.insert(dev_id, m)) [[unlikely]] {
        m->~ExtentMap<Cache>();
        cache.free_aligned(raw, sizeof(ExtentMap<Cache>));
        return std::unexpected(FsError::OutOfMemory);
      }

      return m;
    }

    template <typename Fn>
    void for_each(Fn&& fn) const noexcept {
      maps.range(0, std::numeric_limits<std::uint16_t>::max(), fn);
    }
  };

  using RefcountMap =
      ulib::BPlusTree<RefcountKey, RefcountVal, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using DirtyRefcountSet =
      ulib::BPlusTree<RefcountKey, std::uint8_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using CausalMap =
      ulib::BPlusTree<std::uint64_t, CausalDep, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using OpenRefMap =
      ulib::BPlusTree<std::uint64_t, std::uint32_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using SessionTxMap = ulib::BPlusTree<std::uint64_t, SessionTxSlot<Cache>*, 256,
                                       PageCacheAllocator<Cache>, ulib::NoLock>;
  using DeviceMap = ulib::BPlusTree<std::uint16_t, DeviceDescriptor, 256, PageCacheAllocator<Cache>,
                                    ulib::NoLock>;

  static constexpr std::size_t SMALL_FILE_SLAB_CACHE_SIZE = 16;

  struct StreamHead {
    std::uint64_t seg_id{0};
    std::uint64_t seg_start{0};
    std::uint64_t seg_end{0};
    std::uint64_t cursor{0};
    bool active{false};
  };

  struct SmallFileSlab {
    std::uint64_t group_id{0};
    std::uint64_t base_lba{0};
    std::uint32_t used_blocks{0};
    std::uint32_t total_blocks{0};
    std::uint64_t last_use_seq{0};
    bool active{false};
  };

  using ParentHintMap =
      ulib::BPlusTree<std::uint64_t, std::uint64_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using StreamHintMap =
      ulib::BPlusTree<std::uint64_t, AllocStream, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  using RmapIndex =
      ulib::BPlusTree<RmapKey, std::uint32_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;

  struct TreeAllocator {
    Volume& vol;
    AllocClass cls{AllocClass::User};
    bool track_frees{true};
    bool snapshot_aware{true};

    [[nodiscard]] Result<MetaNodeAlloc> alloc_node() noexcept { return vol.alloc_meta_node(cls); }

    [[nodiscard]] Result<void> free_node(const TreePtr& ptr) noexcept {
      return vol.free_meta_node(ptr, track_frees, snapshot_aware);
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
    std::array<StreamHead, ALLOC_STREAM_COUNT> stream_heads_backup{};
    std::array<SmallFileSlab, SMALL_FILE_SLAB_CACHE_SIZE> small_slabs_backup{};
    std::uint64_t slab_use_seq_backup{0};
    DeviceMap devices_backup;
    bool devices_dirty_backup{false};
    bool rmap_dirty_backup{false};
    SegmentAllocStats alloc_stats_backup{};
    Cache& cache_ref;
    SecondaryAllocMap sec_allocs_backup;

    explicit TxSnapshot(Cache& cache) noexcept
        : reusable_backup{cache},
          deferred_backup{cache},
          refcounts_backup{PageCacheAllocator<Cache>{cache}},
          dirty_refcounts_backup{PageCacheAllocator<Cache>{cache}},
          devices_backup{PageCacheAllocator<Cache>{cache}},
          cache_ref{cache},
          sec_allocs_backup{PageCacheAllocator<Cache>{cache}} {}

    ~TxSnapshot() noexcept {
      sec_allocs_backup.range(0, std::numeric_limits<std::uint16_t>::max(),
                              [&](const std::uint16_t&, SecondaryAllocSlot* slot) noexcept {
                                if (slot != nullptr) {
                                  slot->~SecondaryAllocSlot();
                                  cache_ref.free_aligned(reinterpret_cast<std::byte*>(slot),
                                                         sizeof(SecondaryAllocSlot));
                                }

                                return true;
                              });
      sec_allocs_backup.clear();
    }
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
      m_snap.stream_heads_backup = m_vol.m_stream_heads;
      m_snap.small_slabs_backup = m_vol.m_small_slabs;
      m_snap.slab_use_seq_backup = m_vol.m_slab_use_seq;
      m_snap.alloc_stats_backup = m_vol.m_alloc_stats;
      m_snap.devices_dirty_backup = m_vol.m_devices_dirty;
      m_snap.rmap_dirty_backup = m_vol.m_rmap_dirty;

      if (!m_vol.m_devices.empty()) {
        bool ok = true;
        m_vol.m_devices.range(0, std::numeric_limits<std::uint16_t>::max(),
                              [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                                if (!m_snap.devices_backup.insert(id, desc)) {
                                  ok = false;
                                  return false;
                                }

                                return true;
                              });
        if (!ok) {
          return std::unexpected(FsError::OutOfMemory);
        }
      }

      if (!m_vol.m_sec_allocs.empty()) {
        FsError clone_err = FsError::Ok;
        m_vol.m_sec_allocs.range(
            0, std::numeric_limits<std::uint16_t>::max(),
            [&](const std::uint16_t& id, SecondaryAllocSlot* src) noexcept {
              if (src == nullptr) {
                return true;
              }

              std::byte* raw = m_vol.m_cache.alloc_aligned(sizeof(SecondaryAllocSlot));
              if (raw == nullptr) {
                clone_err = FsError::OutOfMemory;
                return false;
              }

              auto* copy = new (raw) SecondaryAllocSlot{id, m_vol.m_cache};
              copy->next_alloc_lba = src->next_alloc_lba;
              if (auto r = copy->reusable_frees.clone_from(src->reusable_frees); !r) {
                clone_err = r.error();
                copy->~SecondaryAllocSlot();
                m_vol.m_cache.free_aligned(raw, sizeof(SecondaryAllocSlot));
                return false;
              }

              if (auto r = copy->deferred_frees.clone_from(src->deferred_frees); !r) {
                clone_err = r.error();
                copy->~SecondaryAllocSlot();
                m_vol.m_cache.free_aligned(raw, sizeof(SecondaryAllocSlot));
                return false;
              }

              if (!m_snap.sec_allocs_backup.insert(id, copy)) {
                clone_err = FsError::OutOfMemory;
                copy->~SecondaryAllocSlot();
                m_vol.m_cache.free_aligned(raw, sizeof(SecondaryAllocSlot));
                return false;
              }

              return true;
            });
        if (clone_err != FsError::Ok) {
          return std::unexpected(clone_err);
        }
      }

      if (auto r = m_snap.reusable_backup.clone_from(m_vol.m_reusable_frees); !r) {
        return r;
      }

      if (auto r = m_snap.deferred_backup.clone_from(m_vol.m_deferred_frees); !r) {
        return r;
      }

      if (!m_vol.m_refcounts.empty()) {
        bool ok = true;
        RefcountKey rc_lo{.device_id = 0, .physical_lba = 0};
        RefcountKey rc_hi{.device_id = std::numeric_limits<std::uint16_t>::max(),
                          .physical_lba = std::numeric_limits<std::uint64_t>::max()};
        m_vol.m_refcounts.range(rc_lo, rc_hi,
                                [&](const RefcountKey& k, const RefcountVal& v) noexcept {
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
        RefcountKey rc_lo{.device_id = 0, .physical_lba = 0};
        RefcountKey rc_hi{.device_id = std::numeric_limits<std::uint16_t>::max(),
                          .physical_lba = std::numeric_limits<std::uint64_t>::max()};
        m_vol.m_dirty_refcounts.range(rc_lo, rc_hi,
                                      [&](const RefcountKey& k, std::uint8_t v) noexcept {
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
        m_vol.m_rmap_undo_len = 0;
        m_vol.m_rmap_undo_overflow = false;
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
        m_vol.m_rmap_undo_len = 0;
        m_vol.m_rmap_undo_overflow = false;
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
      m_vol.m_rmap_dirty = m_snap.rmap_dirty_backup;

      m_vol.m_stream_heads = m_snap.stream_heads_backup;
      m_vol.m_small_slabs = m_snap.small_slabs_backup;
      m_vol.m_slab_use_seq = m_snap.slab_use_seq_backup;
      m_vol.m_alloc_stats = m_snap.alloc_stats_backup;
      m_vol.m_devices = std::move(m_snap.devices_backup);
      m_vol.clear_sec_allocs();
      m_vol.m_sec_allocs = std::move(m_snap.sec_allocs_backup);
      m_snap.sec_allocs_backup.clear();
      m_vol.m_devices_dirty = m_snap.devices_dirty_backup;
      m_vol.refresh_device_caches();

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
        if (!m_vol.m_rmap_undo_overflow) {
          for (std::size_t i = m_vol.m_rmap_undo_len; i > 0; --i) {
            const RmapUndoEntry& u = m_vol.m_rmap_undo[i - 1];
            if (u.had_old) {
              (void)m_vol.m_rmap.insert(u.key, u.old_blocks);
            } else {
              (void)m_vol.m_rmap.erase(u.key);
            }
          }
        } else {
          (void)m_vol.rebuild_rmap();
        }

        m_vol.m_rmap_undo_len = 0;
        m_vol.m_rmap_undo_overflow = false;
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

  // Temporarily excludes [lo, hi) on `device_id` (and an optional single LBA such as a relocated
  // superblock slot on dev0) from block allocations during evacuation, GC, grow, or shrink.
  class AllocExcludeGuard {
    Volume& m_vol;
    std::uint16_t m_prev_dev{0};
    std::uint64_t m_prev_lo{0};
    std::uint64_t m_prev_hi{0};
    std::uint64_t m_prev_single{0};

   public:
    AllocExcludeGuard(Volume& vol, std::uint64_t lo, std::uint64_t hi, std::uint64_t single = 0,
                      std::uint16_t device_id = 0) noexcept
        : m_vol{vol},
          m_prev_dev{vol.m_alloc_exclude_dev},
          m_prev_lo{vol.m_alloc_exclude_lo},
          m_prev_hi{vol.m_alloc_exclude_hi},
          m_prev_single{vol.m_alloc_exclude_single} {
      m_vol.m_alloc_exclude_dev = device_id;
      m_vol.m_alloc_exclude_lo = lo;
      m_vol.m_alloc_exclude_hi = hi;
      m_vol.m_alloc_exclude_single = single;
    }

    ~AllocExcludeGuard() noexcept {
      m_vol.m_alloc_exclude_dev = m_prev_dev;
      m_vol.m_alloc_exclude_lo = m_prev_lo;
      m_vol.m_alloc_exclude_hi = m_prev_hi;
      m_vol.m_alloc_exclude_single = m_prev_single;
    }

    AllocExcludeGuard(const AllocExcludeGuard&) = delete;
    AllocExcludeGuard& operator=(const AllocExcludeGuard&) = delete;
  };

  struct ResolvedDirEnt {
    DirEntValHeader hdr{};
    std::uint64_t name_hash{0};
    std::uint16_t disambiguator{0};
  };

  struct CoveringExtent {
    Key key{};
    DecodedExtent decoded{};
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

  // Dirty-epoch writeback throttler & memory-pressure bell
  DirtyThrottlePolicy m_throttle_policy{};
  std::uint64_t m_dirty_since_ns{0};
  std::uint64_t m_throttled_flushes{0};
  std::uint64_t m_throttled_syncs{0};
  std::uint64_t m_pressure_reclaims{0};
  bool m_dirty_timer_armed{false};
  bool m_in_throttle{false};

  // Multi-temperature allocation groups & 64 KiB small-file slabs
  std::array<StreamHead, ALLOC_STREAM_COUNT> m_stream_heads{};
  std::array<SmallFileSlab, SMALL_FILE_SLAB_CACHE_SIZE> m_small_slabs{};
  std::uint64_t m_slab_use_seq{0};
  ParentHintMap m_inode_parent_hint;
  StreamHintMap m_inode_stream_hint;
  SegmentAllocStats m_alloc_stats{};

  // Per-segment RMAP index, O(tx_size) undo log, & evacuation exclusion range
  struct RmapUndoEntry {
    RmapKey key{};
    std::uint32_t old_blocks{0};
    bool had_old{false};
  };
  static constexpr std::size_t RMAP_UNDO_CAPACITY = 128;

  RmapIndex m_rmap;
  std::array<RmapUndoEntry, RMAP_UNDO_CAPACITY> m_rmap_undo{};
  std::size_t m_rmap_undo_len{0};
  bool m_rmap_undo_overflow{false};
  std::uint16_t m_alloc_exclude_dev{0};
  std::uint64_t m_alloc_exclude_lo{0};
  std::uint64_t m_alloc_exclude_hi{0};
  std::uint64_t m_alloc_exclude_single{0};
  std::uint64_t m_effective_segment_blocks{SMALL_FILE_SLAB_BLOCKS};
  std::uint64_t m_gc_cursor_seg{0};
  RmapKey m_tier_cursor_key{};

  DeviceMap m_devices;
  SecondaryAllocMap m_sec_allocs;

  std::array<std::uint16_t, ALLOC_STREAM_COUNT> m_fdp_ruhs{0, 1, 2};
  std::array<std::uint16_t, 4> m_tier_device_cache{0, 0, 0, 0};
  std::uint16_t m_dup_meta_rr_cursor{0};
  bool m_devices_dirty{false};
  bool m_dup_meta{false};
  bool m_dup_meta_upgrade_pending{false};
  bool m_in_mount_recovery{false};

  bool m_rmap_dirty{false};
  bool m_rmap_loaded_from_disk{false};
  std::uint64_t m_data_self_heal_count{0};

  [[nodiscard]] std::uint64_t node_block_count() const noexcept { return m_dup_meta ? 2 : 1; }
  [[nodiscard]] std::optional<std::uint16_t> select_dup_meta_mirror_device() noexcept;
  [[nodiscard]] Result<MetaNodeAlloc> alloc_meta_node(AllocClass cls) noexcept;
  [[nodiscard]] Result<void> free_meta_node(const TreePtr& ptr, bool track_frees,
                                            bool snapshot_aware) noexcept;
  void write_secondary_superblocks(std::span<const std::byte> sb_page) noexcept;
  [[nodiscard]] Result<void> upgrade_live_dup_meta_locked(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> relocate_device_meta_mirrors_locked(std::uint16_t device_id,
                                                                 std::uint64_t next_gen) noexcept;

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

  [[nodiscard]] std::uint16_t fdp_ruh_for_stream(AllocStream stream) const noexcept;
  [[nodiscard]] Result<void> write_blocks(std::uint64_t block_lba, std::uint32_t block_count,
                                          std::span<const std::byte> in, bool fua = false,
                                          AllocStream stream = AllocStream::Warm) noexcept;
  void reset_segment_zone_best_effort(std::uint64_t seg_idx) noexcept;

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

  void reset_alloc_groups() noexcept;
  [[nodiscard]] std::uint64_t compute_effective_segment_blocks() const noexcept;
  [[nodiscard]] std::uint64_t effective_segment_blocks() const noexcept {
    return m_effective_segment_blocks;
  }
  [[nodiscard]] bool is_owned_by_other_stream(std::size_t self_idx,
                                              std::uint64_t lba) const noexcept;
  [[nodiscard]] Result<std::optional<StreamHead>> claim_clean_segment(
      std::uint64_t min_blocks) noexcept;
  [[nodiscard]] Result<bool> open_stream_segment(AllocStream stream,
                                                 std::uint64_t min_blocks) noexcept;
  [[nodiscard]] Result<std::optional<std::uint64_t>> reserve_slab_window(
      AllocStream stream, std::uint64_t window_blocks) noexcept;
  [[nodiscard]] bool has_alloc_exclusion() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> alloc_in_non_excluded_range(
      std::uint64_t lo, std::uint64_t hi, std::uint64_t count) noexcept;
  [[nodiscard]] Result<std::uint64_t> alloc_blocks_excluding(std::uint64_t count,
                                                             AllocStream stream) noexcept;
  [[nodiscard]] Result<std::uint64_t> alloc_blocks(std::uint64_t count,
                                                   AllocClass cls = AllocClass::User,
                                                   AllocStream stream = AllocStream::Warm) noexcept;
  [[nodiscard]] Result<std::uint64_t> alloc_small_file_blocks(std::uint64_t ino,
                                                              std::uint32_t count,
                                                              AllocClass cls) noexcept;
  [[nodiscard]] AllocStream classify_write_stream(
      std::uint64_t ino, std::uint64_t logical_offset, std::uint32_t logical_blocks,
      bool is_compaction = false,
      const std::optional<StoragePolicyVal>& pol = std::nullopt) const noexcept;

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

  [[nodiscard]] static constexpr Key rmap_chunk_key(std::uint64_t chunk_no) noexcept {
    return Key{RMAP_OBJECT_ID, chunk_no, 0, 0, RecordType::Rmap, KeyFlags::None};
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

  void record_rmap_undo(const RmapKey& rk) noexcept {
    if (m_tx_depth == 0 || m_rmap_undo_overflow) {
      return;
    }

    if (m_rmap_undo_len >= RMAP_UNDO_CAPACITY) {
      m_rmap_undo_overflow = true;
      return;
    }

    std::uint32_t prev = 0;
    bool had_old = m_rmap.get(rk, prev);
    m_rmap_undo[m_rmap_undo_len++] = RmapUndoEntry{rk, prev, had_old};
  }

  void rmap_insert_extent(const Key& key, const DecodedExtent& de, ValFlags flags) noexcept {
    if (erebus::has_flag(flags, ValFlags::Unwritten) || de.ext.physical_lba == 0 ||
        de.ext.physical_len == 0) {
      return;
    }

    m_rmap_dirty = true;
    for_each_extent_stripe(de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                   std::uint32_t s_blks) noexcept {
      RmapKey rk{
          .physical_lba = s_lba,
          .object_id = key.object_id,
          .logical_offset = key.offset_or_hash,
          .disambiguator = key.disambiguator,
          .device_id = s_dev,
      };
      record_rmap_undo(rk);
      (void)m_rmap.insert(rk, s_blks);
    });
  }

  void rmap_erase_extent(const Key& key, const DecodedExtent& de, ValFlags flags) noexcept {
    if (erebus::has_flag(flags, ValFlags::Unwritten) || de.ext.physical_lba == 0) {
      return;
    }

    m_rmap_dirty = true;
    for_each_extent_stripe(
        de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba, std::uint32_t) noexcept {
          RmapKey rk{
              .physical_lba = s_lba,
              .object_id = key.object_id,
              .logical_offset = key.offset_or_hash,
              .disambiguator = key.disambiguator,
              .device_id = s_dev,
          };
          record_rmap_undo(rk);
          (void)m_rmap.erase(rk);
        });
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

    std::array<std::byte, sizeof(ValHeader) + MAX_EXTENT_RECORD_BYTES> old_raw{};
    typename CowBTree<Dev, Cache>::OldValueCapture old_cap{old_raw, 0, false};
    auto* cap_ptr = (key.record_type == RecordType::Extent) ? &old_cap : nullptr;

    auto slice = std::span{framed.data(), sizeof(vh) + payload.size()};
    TreeAllocator alloc{*this, cls, true, /*snapshot_aware=*/true};
    auto root = m_tree.put(m_sb.main_root, key, slice, gen, alloc, cap_ptr);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (key.record_type == RecordType::Extent) {
      if (old_cap.found && old_cap.len >= sizeof(ValHeader) + sizeof(ExtentPtr) &&
          old_cap.len <= old_raw.size()) {
        if (auto dec = decode_val(std::span{old_raw}.first(old_cap.len))) {
          if (auto old_de = decode_extent_payload(dec->second)) {
            rmap_erase_extent(key, *old_de, dec->first.val_flags);
          }
        }
      }

      if (auto new_de = decode_extent_payload(payload)) {
        rmap_insert_extent(key, *new_de, flags);
      }
    }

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
    std::array<std::byte, sizeof(ValHeader) + MAX_EXTENT_RECORD_BYTES> old_raw{};
    typename CowBTree<Dev, Cache>::OldValueCapture old_cap{old_raw, 0, false};
    auto* cap_ptr = (key.record_type == RecordType::Extent) ? &old_cap : nullptr;

    TreeAllocator alloc{*this, cls, true, /*snapshot_aware=*/true};
    auto root = m_tree.erase(m_sb.main_root, key, gen, alloc, cap_ptr);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (old_cap.found && old_cap.len >= sizeof(ValHeader) + sizeof(ExtentPtr) &&
        old_cap.len <= old_raw.size()) {
      if (auto dec = decode_val(std::span{old_raw}.first(old_cap.len))) {
        if (auto old_de = decode_extent_payload(dec->second)) {
          rmap_erase_extent(key, *old_de, dec->first.val_flags);
        }
      }
    }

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
  [[nodiscard]] Result<bool> validate_superblock_geometry(
      const SuperBlock& sb, std::uint64_t device_blocks) const noexcept;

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

  [[nodiscard]] Result<void> inc_extent_refcount(std::uint16_t device_id,
                                                 std::uint64_t physical_lba,
                                                 std::uint32_t block_count) noexcept;
  [[nodiscard]] Result<void> free_extent_blocks(std::uint16_t device_id, std::uint64_t physical_lba,
                                                std::uint64_t block_count, std::uint64_t ext_gen,
                                                bool check_refcount = true) noexcept;
  [[nodiscard]] Result<void> load_refcounts_and_snapshots() noexcept;
  [[nodiscard]] Result<void> flush_refcounts_to_tree(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> collect_tree_blocks(const TreePtr& root, ExtentMap<Cache>& live,
                                                 ExtentMap<Cache>* reclaim_out,
                                                 SecondaryExtentSets* sec_dst = nullptr) noexcept;
  [[nodiscard]] SessionTxSlot<Cache>* find_session_tx(std::uint64_t owner_id,
                                                      std::uint64_t tx_id) noexcept;
  [[nodiscard]] Result<void> append_session_op(SessionTxSlot<Cache>& slot,
                                               const SessionOpHeader& hdr,
                                               std::string_view name1 = {},
                                               std::string_view name2 = {},
                                               std::span<const std::byte> payload = {}) noexcept;

  [[nodiscard]] std::array<std::byte, 28> build_smk_wrap_aad(
      std::uint32_t version, std::uint32_t key_epoch, std::uint32_t kek_epoch) const noexcept;
  [[nodiscard]] VolumeKey derive_inode_key(std::uint64_t ino) const noexcept;
  [[nodiscard]] ulib::crypto::xchacha20_poly1305::Nonce derive_extent_nonce(
      std::uint64_t ino, std::uint64_t logical_offset, std::uint64_t ext_gen) const noexcept;
  [[nodiscard]] std::array<std::byte, 58> build_extent_aad(std::uint64_t ino,
                                                           std::uint64_t logical_offset,
                                                           const ExtentPtr& ext,
                                                           ValFlags flags) const noexcept;

  [[nodiscard]] Result<std::pair<DecodedExtent, ValFlags>> write_transformed_extent(
      std::uint64_t ino, std::uint64_t logical_offset, std::span<const std::byte> plaintext,
      AllocClass cls, std::optional<AllocStream> stream_override = std::nullopt) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_range(std::uint64_t ino,
                                                          std::uint64_t ext_start_off,
                                                          const DecodedExtent& de, ValFlags flags,
                                                          std::uint64_t byte_off_in_ext,
                                                          std::span<std::byte> out) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_slice(
      std::uint64_t ino, std::uint64_t ext_start_off, const DecodedExtent& de, ValFlags flags,
      std::uint64_t rel_blk_idx, std::size_t in_blk, std::span<std::byte> out) noexcept;

  [[nodiscard]] Result<void> read_and_verify_extent_block(std::uint64_t ino,
                                                          std::uint64_t ext_start_off,
                                                          const DecodedExtent& de, ValFlags flags,
                                                          std::uint64_t rel_blk_idx,
                                                          std::span<std::byte> out_block) noexcept;

  [[nodiscard]] Result<Checksum256> compute_verity_root(std::uint64_t ino,
                                                        std::uint64_t file_size) noexcept;

  [[nodiscard]] Result<PressureReclaimStats> handle_memory_pressure_locked(
      MemoryPressure level) noexcept;
  [[nodiscard]] Result<void> maybe_throttle_writeback() noexcept;

  [[nodiscard]] Result<void> rebuild_rmap() noexcept;
  [[nodiscard]] bool range_has_live_metadata(std::uint64_t range_lo,
                                             std::uint64_t range_hi) noexcept;
  [[nodiscard]] Result<void> evacuate_range_locked(std::uint64_t range_lo, std::uint64_t range_hi,
                                                   std::uint64_t next_gen,
                                                   std::uint64_t max_blocks_budget,
                                                   bool relocate_metadata, GcStats& stats,
                                                   std::uint16_t device_id = 0) noexcept;

  [[nodiscard]] bool quotas_enabled() const noexcept {
    return erebus::has_flag(static_cast<RoCompatFlags>(m_sb.ro_compat_flags),
                            RoCompatFlags::Quotas);
  }

  void apply_stream_hint_from_policy(std::uint64_t ino, const StoragePolicyVal& policy) noexcept;
  [[nodiscard]] Result<std::optional<StoragePolicyVal>> read_storage_policy(
      std::uint64_t ino) noexcept;
  [[nodiscard]] Result<void> inherit_parent_policy(std::uint64_t parent_ino,
                                                   std::uint64_t child_ino, std::uint64_t gen,
                                                   AllocClass cls) noexcept;
  [[nodiscard]] Result<void> quota_check_and_bill_bytes(std::uint32_t uid, std::int64_t excl_delta,
                                                        std::int64_t shared_delta,
                                                        std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<void> quota_check_and_bill_inode(std::uint32_t uid, std::int64_t delta,
                                                        std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<void> quota_free_extent(std::uint32_t owner_uid, const DecodedExtent& de,
                                               std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> quota_transfer_inode(const InodeVal& inode, std::uint32_t new_uid,
                                                  std::uint64_t gen) noexcept;
  [[nodiscard]] Result<TreePtr> build_device_table_tree(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> load_device_table() noexcept;
  void init_primary_device_descriptor() noexcept;
  void refresh_device_caches() noexcept;

  [[nodiscard]] Result<std::pair<std::uint64_t, std::uint32_t>> validate_device_io(
      std::uint16_t device_id, std::uint64_t block_lba, std::uint32_t block_count,
      std::size_t buf_size) const noexcept;
  [[nodiscard]] Result<void> read_blocks_on(std::uint16_t device_id, std::uint64_t block_lba,
                                            std::uint32_t block_count,
                                            std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<void> write_blocks_on(std::uint16_t device_id, std::uint64_t block_lba,
                                             std::uint32_t block_count,
                                             std::span<const std::byte> in, bool fua = false,
                                             AllocStream stream = AllocStream::Warm) noexcept;
  [[nodiscard]] Result<void> flush_all_devices() noexcept;
  [[nodiscard]] Result<void> read_and_heal_extent_raw(std::uint64_t ino,
                                                      std::uint64_t ext_start_off,
                                                      const DecodedExtent& de, ValFlags flags,
                                                      std::span<std::byte> out_raw,
                                                      bool bypass_cache = false,
                                                      bool decrypt_output = false) noexcept;
  [[nodiscard]] Result<TreePtr> build_rmap_tree(std::uint64_t next_gen) noexcept;
  [[nodiscard]] Result<void> load_rmap_tree() noexcept;

  [[nodiscard]] Result<SecondaryAllocSlot*> get_or_create_sec_alloc(
      std::uint16_t device_id) noexcept;
  void clear_sec_allocs() noexcept;
  [[nodiscard]] Result<std::uint64_t> alloc_blocks_on(std::uint16_t device_id, std::uint64_t count,
                                                      AllocClass cls, AllocStream stream) noexcept;
  [[nodiscard]] Result<void> free_blocks_on(std::uint16_t device_id, std::uint64_t physical_lba,
                                            std::uint64_t block_count, std::uint64_t ext_gen,
                                            bool check_refcount = true) noexcept;
  [[nodiscard]] Result<void> rebuild_secondary_allocators() noexcept;
  void commit_secondary_deferred_frees() noexcept;
  [[nodiscard]] std::uint16_t fdp_ruh_for_device(std::uint16_t device_id,
                                                 AllocStream stream) const noexcept;
  [[nodiscard]] Result<std::optional<std::uint64_t>> alloc_from_existing_slab(
      std::uint64_t group_id, std::uint32_t count) noexcept;
  [[nodiscard]] SmallFileSlab* select_slab_victim() noexcept;
  [[nodiscard]] Result<std::uint64_t> alloc_secondary_excluding(SecondaryAllocSlot* slot,
                                                                std::uint64_t total_blocks,
                                                                std::uint64_t count) noexcept;
  void discard_secondary_frees(std::uint16_t id, SecondaryAllocSlot* slot) noexcept;
  void reset_secondary_zns_zones(std::uint16_t id, SecondaryAllocSlot* slot) noexcept;

  struct ValidatedExtent {
    DecodedExtent de{};
    ValFlags flags{ValFlags::None};
    std::uint64_t end_off{0};
  };
  [[nodiscard]] static std::optional<ValidatedExtent> decode_validated_extent(
      std::span<const std::byte> raw, std::uint64_t start_off) noexcept;
  [[nodiscard]] Result<void> commit_single_block_extent(std::uint64_t ino, InodeVal& inode,
                                                        std::uint64_t blk_off,
                                                        const std::optional<CoveringExtent>& cov,
                                                        const DecodedExtent& de, ValFlags ext_flags,
                                                        std::uint64_t gen, AllocClass cls) noexcept;
  [[nodiscard]] Result<std::size_t> write_inline_small(std::uint64_t ino, InodeVal& inode,
                                                       std::uint64_t offset,
                                                       std::span<const std::byte> data,
                                                       std::uint64_t new_size,
                                                       std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> prepare_write_from_inline(std::uint64_t ino, InodeVal& inode,
                                                       std::uint64_t offset, std::size_t data_len,
                                                       std::uint64_t gen) noexcept;
  [[nodiscard]] Result<std::pair<bool, bool>> check_batch_write_overlap(
      std::uint64_t ino, std::uint64_t blk_off, std::uint64_t run_end) noexcept;
  [[nodiscard]] Result<std::size_t> write_aligned_run(std::uint64_t ino, InodeVal& inode,
                                                      std::uint64_t blk_off,
                                                      std::span<const std::byte> remaining_data,
                                                      std::uint64_t gen) noexcept;
  [[nodiscard]] Result<std::size_t> write_partial_block(std::uint64_t ino, InodeVal& inode,
                                                        std::uint64_t blk_off, std::size_t in_blk,
                                                        std::span<const std::byte> chunk_data,
                                                        AlignedPage<Cache>& page,
                                                        std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> truncate_to_zero(std::uint64_t ino, InodeVal& inode,
                                              std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> truncate_shrink_inline(std::uint64_t ino, const InodeVal& inode,
                                                    std::uint64_t new_size,
                                                    std::uint64_t gen) noexcept;
  [[nodiscard]] Result<std::optional<std::pair<Key, ValidatedExtent>>> find_straddling_extent(
      std::uint64_t ino, std::uint64_t keep_end) noexcept;
  [[nodiscard]] Result<void> trim_straddling_extent(std::uint64_t ino, InodeVal& inode,
                                                    const Key& key, ValidatedExtent& straddle,
                                                    std::uint64_t keep_end, std::uint64_t new_size,
                                                    std::size_t tail_off,
                                                    bool& tail_zeroed_via_straddle,
                                                    std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> truncate_trim_straddling_extents(
      std::uint64_t ino, InodeVal& inode, std::uint64_t keep_end, std::uint64_t new_size,
      std::size_t tail_off, bool& tail_zeroed_via_straddle, std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> truncate_zero_tail_block(std::uint64_t ino, InodeVal& inode,
                                                      std::uint64_t new_size, std::size_t tail_off,
                                                      bool tail_zeroed_via_straddle,
                                                      std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> truncate_erase_tail_extents(std::uint64_t ino, InodeVal& inode,
                                                         std::uint64_t keep_end,
                                                         std::uint64_t gen) noexcept;
  [[nodiscard]] Result<std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>>
  try_compress_extent_lz4(std::span<const std::byte> plaintext, bool encrypt) noexcept;
  [[nodiscard]] std::uint8_t select_cross_device_peers(
      RedundancyProfile red, std::uint16_t primary_dev,
      std::array<std::uint16_t, MAX_EXTENT_REPLICAS>& peer_devs,
      std::uint8_t& peer_count) const noexcept;
  [[nodiscard]] Result<void> write_extent_stripes(const DecodedExtent& de, bool cross_device,
                                                  bool encrypt, std::uint32_t phys_blocks,
                                                  std::span<const std::byte> phys_ro,
                                                  AllocStream stream) noexcept;
  [[nodiscard]] Result<bool> read_extent_fast_path_dev0(std::uint64_t ino, const ExtentPtr& ext,
                                                        std::uint32_t phys_blocks,
                                                        std::uint64_t byte_off_in_ext,
                                                        std::span<std::byte> out) noexcept;
  [[nodiscard]] Result<void> decompress_extent_range_lz4(const ExtentPtr& ext,
                                                         std::span<std::byte> phys_span,
                                                         std::uint64_t byte_off_in_ext,
                                                         std::span<std::byte> out,
                                                         bool is_enc) noexcept;
  template <typename VerifyFn>
  [[nodiscard]] Result<bool> recover_mirror_extent(const DecodedExtent& de,
                                                   std::uint32_t phys_blocks, bool primary_online,
                                                   std::span<std::byte> out_raw,
                                                   VerifyFn&& verify_raw) noexcept;
  template <typename VerifyFn>
  [[nodiscard]] Result<bool> recover_ecrs_extent(const DecodedExtent& de, std::uint32_t phys_blocks,
                                                 bool primary_rd_ok, bool primary_online,
                                                 std::span<std::byte> out_raw,
                                                 VerifyFn&& verify_raw) noexcept;

  struct WalFrameRef {
    std::uint64_t global_lsn{0};
    std::uint64_t block_lba{0};
    std::uint32_t shard_id{0};
  };
  [[nodiscard]] static bool validate_wal_frame_records(std::span<const std::byte> payload,
                                                       std::uint32_t expected_count) noexcept;
  [[nodiscard]] Result<void> scan_wal_shard_frames(std::uint32_t shard_id,
                                                   std::span<std::byte> frame_buf,
                                                   WalFrameRef* refs, std::size_t& ref_count,
                                                   std::uint64_t& max_lsn) noexcept;
  [[nodiscard]] Result<void> reserve_wal_frame_blocks(
      std::span<const std::byte> payload, std::span<const std::uint64_t, 3> slots) noexcept;
  [[nodiscard]] Result<void> apply_wal_frame_records(std::span<const std::byte> payload,
                                                     TreeAllocator& alloc) noexcept;
  [[nodiscard]] Result<void> fsck_verify_and_collect_live(ExtentMap<Cache>& live,
                                                          SecondaryExtentSets& sec_live) noexcept;
  [[nodiscard]] Result<void> fsck_check_allocator_bounds(
      const ExtentMap<Cache>& live, const SecondaryExtentSets& sec_live) noexcept;
  [[nodiscard]] Result<void> fsck_verify_orphans() noexcept;
  [[nodiscard]] Result<void> fsck_record_extent_refcounts(const DecodedExtent& de,
                                                          RefcountMap& actual_refs,
                                                          SecondaryExtentSets& sec_seen) noexcept;
  [[nodiscard]] Result<void> fsck_verify_refcounts_and_sec_extents() noexcept;
  [[nodiscard]] Result<void> fsck_verify_quotas() noexcept;

  [[nodiscard]] Result<void> read_stripe_blocks(std::uint16_t dev_id, std::uint64_t lba,
                                                std::uint32_t phys_blocks,
                                                std::span<std::byte> dst) noexcept;
  [[nodiscard]] Result<void> repoint_rmap_owners(std::uint16_t src_dev, std::uint64_t old_lba,
                                                 std::uint16_t dst_dev, std::uint64_t new_lba,
                                                 std::uint64_t next_gen,
                                                 std::optional<DeviceTier> new_tier,
                                                 std::uint64_t* moved_extents_out,
                                                 bool& snap_pinned_out) noexcept;
  [[nodiscard]] Result<void> transfer_refcount_entry(std::uint16_t src_dev, std::uint64_t old_lba,
                                                     std::uint16_t dst_dev,
                                                     std::uint64_t new_lba) noexcept;
  [[nodiscard]] Result<void> evacuate_data_range_locked(
      std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t next_gen,
      std::uint64_t max_blocks_budget, std::uint64_t& moved_this_call, GcStats& stats,
      std::uint16_t device_id) noexcept;
  [[nodiscard]] Result<void> mark_aux_tree_dirty_in_range(const TreePtr& root,
                                                          std::uint64_t range_lo,
                                                          std::uint64_t range_hi,
                                                          std::uint64_t nblks, bool& dirty_flag,
                                                          GcStats& stats) noexcept;
  [[nodiscard]] Result<void> evacuate_metadata_range_locked(
      std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t next_gen,
      std::uint64_t max_blocks_budget, std::uint64_t& moved_this_call, GcStats& stats) noexcept;
  [[nodiscard]] std::optional<std::uint16_t> pick_evacuation_target(
      std::uint16_t src_dev, const DecodedExtent& de) const noexcept;
  [[nodiscard]] bool read_or_recover_evac_stripe(std::uint16_t device_id,
                                                 const DeviceDescriptor& src_desc,
                                                 std::uint64_t owner_ino, std::uint64_t owner_off,
                                                 std::uint64_t old_lba, std::uint32_t phys_blocks,
                                                 const DecodedExtent& de, ValFlags flags,
                                                 bool is_parity,
                                                 std::span<std::byte> raw_buf) noexcept;
  void advance_tier_cursor(const RmapKey& cur) noexcept;
  [[nodiscard]] std::optional<DeviceTier> resolve_desired_tier(std::uint64_t ino) noexcept;
  [[nodiscard]] Result<void> check_snapshots_overlap_resize(
      std::uint64_t new_mid_slot, std::optional<std::uint64_t> tail_limit) noexcept;
  [[nodiscard]] Result<void> commit_volume_resize_locked(
      std::uint64_t old_total, std::uint64_t new_total_blocks,
      std::span<const std::uint64_t, 3> old_slots, std::span<const std::uint64_t, 3> new_slots,
      std::uint64_t next_gen, bool is_shrink) noexcept;

  struct DedupExtRec {
    Key key{};
    DecodedExtent de{};
    ValFlags flags{ValFlags::None};
  };
  [[nodiscard]] Result<std::pair<std::uint32_t, std::size_t>> collect_dedup_candidates(
      std::uint64_t ino, std::uint32_t limit, DedupExtRec* recs) noexcept;
  [[nodiscard]] std::optional<std::pair<std::uint64_t, std::uint64_t>> find_live_dedup_owner(
      const DedupHintVal& hint) const noexcept;
  [[nodiscard]] bool is_dedup_shadow_safe(std::uint64_t ino, const Key& er_key,
                                          std::uint64_t logical_len, std::uint64_t cur_gen,
                                          std::uint64_t cand_gen) noexcept;
  [[nodiscard]] Result<void> merge_dedup_extent(std::uint64_t ino, std::uint32_t owner_uid,
                                                const DedupExtRec& er, std::uint64_t cand_ino,
                                                const DecodedExtent& cand_de, ValFlags cand_flags,
                                                std::uint64_t gen, DedupStats& stats) noexcept;
  [[nodiscard]] Result<bool> try_dedup_extent_against_bucket(
      std::uint64_t ino, std::uint32_t owner_uid, const DedupExtRec& er,
      std::span<const std::byte> cur_plain, std::span<std::byte> scratch_b, const Checksum128& hash,
      std::uint64_t prefix, std::uint64_t gen, std::uint16_t& target_slot_out,
      DedupStats& stats) noexcept;

  [[nodiscard]] Result<void> clear_reflink_destination(std::uint64_t dst_ino, const InodeVal& dst,
                                                       std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> reflink_encrypted_extent(std::uint64_t src_ino, std::uint64_t dst_ino,
                                                      const Key& k, const DecodedExtent& de,
                                                      ValFlags src_flags,
                                                      std::uint64_t gen) noexcept;
  [[nodiscard]] Result<void> reflink_unencrypted_extent(const InodeVal& src, const InodeVal& dst,
                                                        const Key& k, const DecodedExtent& de,
                                                        ValFlags src_flags,
                                                        std::span<const std::byte> raw_payload,
                                                        std::uint64_t gen) noexcept;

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
        m_session_txs{PageCacheAllocator<Cache>{cache}},
        m_inode_parent_hint{PageCacheAllocator<Cache>{cache}},
        m_inode_stream_hint{PageCacheAllocator<Cache>{cache}},
        m_rmap{PageCacheAllocator<Cache>{cache}},
        m_devices{PageCacheAllocator<Cache>{cache}},
        m_sec_allocs{PageCacheAllocator<Cache>{cache}} {}

  ~Volume() noexcept {
    lock_volume();
    clear_session_txs();
    clear_sec_allocs();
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

  [[nodiscard]] static constexpr Key refcount_key(std::uint16_t device_id,
                                                  std::uint64_t physical_lba) noexcept {
    return Key{REFCOUNT_OBJECT_ID, physical_lba,         0,
               device_id,          RecordType::Refcount, KeyFlags::None};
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
  [[nodiscard]] Result<void> mount(bool read_only = false) noexcept;
  [[nodiscard]] Result<void> fsync() noexcept;
  [[nodiscard]] Result<void> fsync_inode(std::uint64_t ino, std::uint32_t shard_id = 0) noexcept;
  [[nodiscard]] Result<void> flush_wal_shard(std::uint32_t shard_id) noexcept;
  void set_active_wal_shard(std::uint32_t shard_id) noexcept;
  [[nodiscard]] Result<void> sync() noexcept;
  [[nodiscard]] Result<void> fsck() noexcept;
  [[nodiscard]] Result<ScrubStats> scrub(const ScrubOptions& opts = {}) noexcept;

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
  [[nodiscard]] Result<void> rotate_kek(VolumeKeyView old_kek, VolumeKeyView new_kek) noexcept;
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

  [[nodiscard]] SegmentAllocStats alloc_stats() const noexcept { return m_alloc_stats; }

  [[nodiscard]] std::size_t rmap_entry_count() const noexcept { return m_rmap.size(); }
  [[nodiscard]] std::uint64_t segment_live_blocks(std::uint64_t seg_id) const noexcept;
  [[nodiscard]] Result<GcStats> evacuate_segment(std::uint64_t seg_id,
                                                 bool relocate_metadata = true,
                                                 bool checkpoint = true) noexcept;
  [[nodiscard]] Result<GcStats> gc_segments(const GcOptions& opts = {}) noexcept;
  [[nodiscard]] Result<ShrinkStats> shrink_volume(std::uint64_t new_total_blocks) noexcept;
  [[nodiscard]] Result<GrowStats> grow_volume(std::uint64_t new_total_blocks = 0) noexcept;
  [[nodiscard]] Result<DeviceEvacuateStats> evacuate_device(std::uint16_t device_id,
                                                            std::uint64_t max_blocks = 0) noexcept;
  [[nodiscard]] Result<void> remove_device(std::uint16_t device_id) noexcept;
  [[nodiscard]] Result<TierMigrateStats> migrate_tiers(
      const TierMigrateOptions& opts = {}) noexcept;

  [[nodiscard]] Result<void> set_inode_stream_hint(std::uint64_t ino, AllocStream stream) noexcept {
    if (!m_inode_stream_hint.insert(ino, stream)) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    return {};
  }

  void clear_inode_stream_hint(std::uint64_t ino) noexcept { (void)m_inode_stream_hint.erase(ino); }

  [[nodiscard]] static constexpr Key storage_policy_key(std::uint64_t ino) noexcept {
    return Key{ino, STORAGE_POLICY_OFFSET, 0, 0, RecordType::Policy, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key quota_key(std::uint64_t quota_id) noexcept {
    return Key{quota_id, 0, 0, 0, RecordType::Quota, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key dedup_hint_key(std::uint64_t hash_prefix,
                                                    std::uint16_t disambig = 0) noexcept {
    return Key{DEDUP_OBJECT_ID, hash_prefix, 0, disambig, RecordType::DedupHint, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key device_desc_key(std::uint16_t device_id) noexcept {
    return Key{DEVICE_TABLE_OBJECT_ID, device_id, 0, 0, RecordType::DeviceDesc, KeyFlags::None};
  }

  [[nodiscard]] Result<void> set_storage_policy(std::uint64_t ino,
                                                const StoragePolicyVal& policy) noexcept;
  [[nodiscard]] Result<std::optional<StoragePolicyVal>> get_storage_policy(
      std::uint64_t ino) noexcept;
  [[nodiscard]] Result<void> clear_storage_policy(std::uint64_t ino) noexcept;

  [[nodiscard]] Result<void> set_quota(std::uint64_t quota_id, std::uint64_t soft_limit_bytes,
                                       std::uint64_t hard_limit_bytes,
                                       std::uint64_t inode_limit = 0) noexcept;
  [[nodiscard]] Result<std::optional<QuotaVal>> get_quota(std::uint64_t quota_id) noexcept;
  [[nodiscard]] Result<void> clear_quota(std::uint64_t quota_id) noexcept;
  [[nodiscard]] Result<QuotaVal> recompute_quota(std::uint64_t quota_id) noexcept;

  [[nodiscard]] Result<DedupStats> dedup_inode(std::uint64_t ino,
                                               std::uint32_t max_extents = 64) noexcept;
  [[nodiscard]] Result<DedupStats> dedup_scan_and_merge(std::uint32_t max_extents = 64) noexcept;

  [[nodiscard]] Result<void> register_device(const DeviceDescriptor& desc) noexcept;
  [[nodiscard]] Result<void> set_device_state(std::uint16_t device_id, DeviceState state) noexcept;
  [[nodiscard]] Result<DeviceDescriptor> device_descriptor(std::uint16_t device_id) const noexcept;
  [[nodiscard]] std::size_t device_count() const noexcept { return m_devices.size(); }
  template <typename Fn>
  void for_each_device(Fn&& visitor) const noexcept {
    m_devices.range(
        0, std::numeric_limits<std::uint16_t>::max(),
        [&](const std::uint16_t&, const DeviceDescriptor& desc) noexcept { return visitor(desc); });
  }
  [[nodiscard]] std::uint16_t select_device_for_tier(DeviceTier tier) const noexcept;

  [[nodiscard]] bool dup_meta_enabled() const noexcept { return m_dup_meta; }
  [[nodiscard]] std::uint64_t meta_self_heal_count() const noexcept {
    return m_tree.self_heal_count();
  }

  [[nodiscard]] std::uint64_t data_self_heal_count() const noexcept {
    return m_data_self_heal_count;
  }

  [[nodiscard]] bool rmap_loaded_from_disk() const noexcept { return m_rmap_loaded_from_disk; }
};
}  // namespace orbis

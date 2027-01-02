export module erebus.orbis:volume_guards;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::TxGuard::begin() noexcept {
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
    m_vol.m_refcounts.range(rc_lo, rc_hi, [&](const RefcountKey& k, const RefcountVal& v) noexcept {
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
    m_vol.m_dirty_refcounts.range(rc_lo, rc_hi, [&](const RefcountKey& k, std::uint8_t v) noexcept {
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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::TxGuard::commit() noexcept {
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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Volume<Dev, Cache, Rt>::TxGuard::~TxGuard() noexcept {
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
}  // namespace orbis

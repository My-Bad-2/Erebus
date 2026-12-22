export module erebus.orbis:volume_gc;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rebuild_rmap() noexcept {
  m_rmap.clear();
  if (m_sb.main_root.empty()) {
    return {};
  }

  return m_tree.walk_tree(
      m_sb.main_root, [](const TreePtr&) noexcept -> Result<bool> { return true; },
      [this](const Key& k, std::span<const std::byte> raw) noexcept -> Result<bool> {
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
        if (ext.device_id != 0 || ext.physical_lba == 0 || ext.physical_len == 0 ||
            (ext.physical_len % BLOCK_SIZE) != 0) {
          return true;
        }

        RmapKey rk{
            .physical_lba = ext.physical_lba,
            .object_id = k.object_id,
            .logical_offset = k.offset_or_hash,
            .disambiguator = k.disambiguator,
        };
        if (!m_rmap.insert(rk, extent_stored_blocks(ext))) [[unlikely]] {
          return std::unexpected(FsError::OutOfMemory);
        }

        return true;
      });
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::uint64_t Volume<Dev, Cache, Rt>::segment_live_blocks(std::uint64_t seg_id) const noexcept {
  std::uint64_t seg_blks = effective_segment_blocks();
  std::uint64_t seg_start = seg_id * seg_blks;
  std::uint64_t seg_end = seg_start + seg_blks;
  std::uint64_t scan_lo =
      seg_start >= MAX_STORED_EXTENT_BLOCKS ? (seg_start - MAX_STORED_EXTENT_BLOCKS + 1) : 0;

  RmapKey lo{.physical_lba = scan_lo};
  RmapKey hi{
      .physical_lba = seg_end > 0 ? (seg_end - 1) : 0,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
  };

  std::uint64_t live = 0;
  std::uint64_t last_lba = 0;
  m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& phys_blks) noexcept {
    // Count each shared physical extent once even when multiple reflinked owners exist.
    if (rk.physical_lba == last_lba) {
      return true;
    }

    std::uint64_t ext_end = rk.physical_lba + phys_blks;
    if (ext_end > seg_start && rk.physical_lba < seg_end) {
      std::uint64_t ov_lo = std::max(rk.physical_lba, seg_start);
      std::uint64_t ov_hi = std::min(ext_end, seg_end);
      live += (ov_hi - ov_lo);
      last_lba = rk.physical_lba;
    }

    return true;
  });

  return live;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::range_has_live_metadata(std::uint64_t range_lo,
                                                     std::uint64_t range_hi) noexcept {
  auto check_tree = [&](const TreePtr& root) noexcept -> bool {
    if (root.empty()) {
      return false;
    }

    auto r = m_tree.has_node_in_range(root, range_lo, range_hi);
    // Conservative on read/verify error: refuse to reset a zone we cannot prove empty.
    return !r || *r;
  };

  return check_tree(m_sb.main_root) || check_tree(m_sb.alloc_root) || check_tree(m_sb.snap_root) ||
         check_tree(m_sb.device_table_ptr) || check_tree(m_sb.rmap_root);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::evacuate_range_locked(
    std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t next_gen,
    std::uint64_t max_blocks_budget, bool relocate_metadata, GcStats& stats) noexcept {
  if (range_lo >= range_hi) {
    return {};
  }

  std::uint64_t scan_lo =
      range_lo >= MAX_STORED_EXTENT_BLOCKS ? (range_lo - MAX_STORED_EXTENT_BLOCKS + 1) : 0;

  RmapKey lo{.physical_lba = scan_lo};
  RmapKey hi{
      .physical_lba = range_hi - 1,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
  };

  std::uint64_t moved_this_call = 0;

  // Phase 1: Zero-knowledge data extent relocation via RMAP (works even on locked volumes).
  while (moved_this_call < max_blocks_budget) {
    std::optional<RmapKey> first_owner{};
    std::uint32_t phys_blocks = 0;

    m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
      if (rk.physical_lba + blks > range_lo && rk.physical_lba < range_hi) {
        first_owner = rk;
        phys_blocks = blks;
        return false;
      }

      return true;
    });

    if (!first_owner) {
      break;
    }

    if (phys_blocks == 0 || phys_blocks > MAX_STORED_EXTENT_BLOCKS) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (moved_this_call > 0 && moved_this_call + phys_blocks > max_blocks_budget) {
      stats.budget_exhausted = true;
      break;
    }

    std::uint64_t old_lba = first_owner->physical_lba;
    Key first_key =
        extent_key(first_owner->object_id, first_owner->logical_offset, first_owner->disambiguator);
    std::array<std::byte, sizeof(ExtentPtr)> first_buf{};
    auto first_rec = get_main_record(first_key, first_buf);
    if (!first_rec || first_rec->second != sizeof(ExtentPtr)) [[unlikely]] {
      return std::unexpected(first_rec ? FsError::CorruptNode : first_rec.error());
    }

    ExtentPtr first_ext{};
    std::memcpy(&first_ext, first_buf.data(), sizeof(first_ext));
    if (first_ext.physical_lba != old_lba || extent_stored_blocks(first_ext) != phys_blocks)
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    AlignedPage<Cache> raw_buf{m_cache, static_cast<std::size_t>(phys_blocks) * BLOCK_SIZE};
    if (!raw_buf.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    // Read through BlockCache so dirty uncommitted blocks are never read stale from media.
    for (std::uint32_t b = 0; b < phys_blocks; ++b) {
      auto pinned = m_block_cache.get_or_read(old_lba + b);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      std::memcpy(raw_buf.data() + static_cast<std::size_t>(b) * BLOCK_SIZE, pinned->data(),
                  BLOCK_SIZE);
    }

    // Verify integrity of unencrypted extents before relocation; encrypted extents move verbatim
    // (their AEAD nonce & AAD exclude physical_lba, so zero-knowledge relocation preserves tags).
    if (!erebus::has_flag(first_rec->first.val_flags, ValFlags::Encrypted)) {
      if (ulib::crypto::Blake3::hash<16>(raw_buf.span().first(first_ext.physical_len)) !=
          first_ext.checksum) [[unlikely]] {
        return std::unexpected(FsError::ChecksumMismatch);
      }
    }

    auto new_lba = alloc_blocks(phys_blocks, AllocClass::Reclaim, AllocStream::Cold);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto r = write_blocks(*new_lba, phys_blocks, raw_buf.span(), false, AllocStream::Cold);
        !r) {
      return r;
    }

    // Repoint every live owner (including reflinked clones) of old_lba to *new_lba.
    bool any_snap_pinned = false;
    RmapKey owner_lo{.physical_lba = old_lba};
    RmapKey owner_hi{
        .physical_lba = old_lba,
        .object_id = std::numeric_limits<std::uint64_t>::max(),
        .logical_offset = std::numeric_limits<std::uint64_t>::max(),
        .disambiguator = std::numeric_limits<std::uint16_t>::max(),
    };

    while (true) {
      std::optional<RmapKey> cur_owner{};
      m_rmap.range(owner_lo, owner_hi, [&](const RmapKey& rk, const std::uint32_t&) noexcept {
        cur_owner = rk;
        return false;
      });
      if (!cur_owner) {
        break;
      }

      Key ok =
          extent_key(cur_owner->object_id, cur_owner->logical_offset, cur_owner->disambiguator);
      std::array<std::byte, sizeof(ExtentPtr)> obuf{};
      auto orec = get_main_record(ok, obuf);
      if (!orec || orec->second != sizeof(ExtentPtr)) [[unlikely]] {
        return std::unexpected(orec ? FsError::CorruptNode : orec.error());
      }

      ExtentPtr oext{};
      std::memcpy(&oext, obuf.data(), sizeof(oext));
      if (m_active_snap_count > 0 && oext.generation < m_max_snap_extent_gen) {
        any_snap_pinned = true;
      }

      oext.physical_lba = *new_lba;
      if (auto pr = put_main_record(ok, std::as_bytes(std::span{&oext, 1}), next_gen,
                                    AllocClass::Reclaim, orec->first.val_flags,
                                    /*stage_wal=*/false);
          !pr) {
        return pr;
      }

      ++stats.extents_relocated;
    }

    // Transfer delayed refcount entry if this extent is shared via reflink.
    RefcountVal rv{};
    if (m_refcounts.get(old_lba, rv) && rv.refcount > 1) {
      (void)m_refcounts.erase(old_lba);
      rv.physical_lba = *new_lba;
      if (!m_refcounts.insert(*new_lba, rv) || !m_dirty_refcounts.insert(old_lba, 1) ||
          !m_dirty_refcounts.insert(*new_lba, 1)) [[unlikely]] {
        return std::unexpected(FsError::OutOfMemory);
      }

      m_refcounts_dirty = true;
    }

    if (!any_snap_pinned) {
      if (auto fr = free_blocks(old_lba, phys_blocks, 0, /*committed_data=*/true,
                                /*snapshot_aware=*/false);
          !fr) {
        return fr;
      }
    }

    moved_this_call += phys_blocks;
    stats.blocks_relocated += phys_blocks;
  }

  // Phase 2: Relocate CoW B+tree metadata nodes inside [range_lo, range_hi).
  if (relocate_metadata && moved_this_call < max_blocks_budget) {
    std::uint64_t nblks = node_block_count();
    std::uint64_t meta_nodes_budget = (max_blocks_budget - moved_this_call) / nblks;
    if (meta_nodes_budget == 0) {
      stats.budget_exhausted = true;
      return {};
    }

    std::uint64_t main_moved = 0;
    TreeAllocator main_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/true};
    auto new_main = m_tree.relocate_range(m_sb.main_root, range_lo, range_hi, next_gen, main_alloc,
                                          main_moved, meta_nodes_budget);
    if (!new_main) {
      return std::unexpected(new_main.error());
    }

    m_sb.main_root = *new_main;
    if (main_moved > 0) {
      std::uint64_t main_blocks = main_moved * nblks;
      m_dirty = true;
      stats.metadata_nodes_relocated += main_moved;
      stats.blocks_relocated += main_blocks;
      moved_this_call += main_blocks;
    }

    if (!m_sb.snap_root.empty() && moved_this_call < max_blocks_budget) {
      std::uint64_t snap_budget = (max_blocks_budget - moved_this_call) / nblks;
      if (snap_budget == 0) {
        stats.budget_exhausted = true;
        return {};
      }

      std::uint64_t snap_moved = 0;
      TreeAllocator snap_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
      auto new_snap = m_tree.relocate_range(m_sb.snap_root, range_lo, range_hi, next_gen,
                                            snap_alloc, snap_moved, snap_budget);
      if (!new_snap) {
        return std::unexpected(new_snap.error());
      }

      m_sb.snap_root = *new_snap;
      if (snap_moved > 0) {
        std::uint64_t snap_blocks = snap_moved * nblks;
        m_dirty = true;
        stats.metadata_nodes_relocated += snap_moved;
        stats.blocks_relocated += snap_blocks;
        moved_this_call += snap_blocks;
      }
    }

    if (!m_sb.rmap_root.empty()) {
      auto r = m_tree.for_each_node(m_sb.rmap_root,
                                    [&](std::uint64_t lba, std::uint64_t) noexcept -> Result<void> {
                                      if (lba < range_hi && lba + nblks > range_lo) {
                                        m_rmap_dirty = true;
                                        m_dirty = true;
                                        ++stats.metadata_nodes_relocated;
                                        stats.blocks_relocated += nblks;
                                      }

                                      return {};
                                    });

      if (!r) {
        return r;
      }
    }

    if (!m_sb.device_table_ptr.empty()) {
      auto r = m_tree.for_each_node(m_sb.device_table_ptr,
                                    [&](std::uint64_t lba, std::uint64_t) noexcept -> Result<void> {
                                      if (lba < range_hi && lba + nblks > range_lo) {
                                        m_devices_dirty = true;
                                        m_dirty = true;
                                        ++stats.metadata_nodes_relocated;
                                        stats.blocks_relocated += nblks;
                                      }

                                      return {};
                                    });

      if (!r) {
        return r;
      }
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<GcStats> Volume<Dev, Cache, Rt>::evacuate_segment(std::uint64_t seg_id,
                                                         bool relocate_metadata,
                                                         bool checkpoint) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  std::uint64_t seg_blks = effective_segment_blocks();
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
  std::uint64_t range_lo = std::max(data_start, seg_id * seg_blks);
  std::uint64_t range_hi = std::min(slots[2], (seg_id + 1) * seg_blks);
  if (range_lo >= range_hi) {
    return std::unexpected(FsError::OutOfBounds);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  AllocExcludeGuard excl{*this, range_lo, range_hi};
  for (StreamHead& head : m_stream_heads) {
    if (head.active && head.seg_start < range_hi && head.seg_end > range_lo) {
      head.active = false;
    }
  }

  for (SmallFileSlab& slab : m_small_slabs) {
    if (slab.active && slab.base_lba < range_hi && slab.base_lba + slab.total_blocks > range_lo) {
      slab.active = false;
    }
  }

  GcStats stats{};
  stats.segments_scanned = 1;
  std::uint64_t next_gen = m_sb.generation + 1;
  if (auto r = evacuate_range_locked(range_lo, range_hi, next_gen,
                                     std::numeric_limits<std::uint64_t>::max(), relocate_metadata,
                                     stats);
      !r) {
    return std::unexpected(r.error());
  }

  if (stats.blocks_relocated > 0) {
    stats.segments_evacuated = 1;
    if (checkpoint) {
      if (auto r = checkpoint_epoch_locked(next_gen); !r) {
        return std::unexpected(r.error());
      }
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  if (checkpoint && stats.segments_evacuated > 0 && m_active_snap_count == 0 &&
      segment_live_blocks(seg_id) == 0) {
    reset_segment_zone_best_effort(seg_id);
  }

  return stats;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<GcStats> Volume<Dev, Cache, Rt>::gc_segments(const GcOptions& opts) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  GcStats stats{};
  if (opts.max_segments == 0 || opts.max_relocate_blocks == 0) {
    return stats;
  }

  std::uint64_t seg_blks = effective_segment_blocks();
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
  if (slots[2] <= data_start) {
    return stats;
  }

  std::uint64_t first_seg = data_start / seg_blks;
  std::uint64_t last_seg = (slots[2] - 1) / seg_blks;

  // Single-pass cost-benefit victim selection over m_rmap: rank eligible segments by highest
  // free_pct (lowest write amplification), tie-broken by lowest seg_id.
  struct GcCandidate {
    std::uint64_t seg_id{0};
    std::uint64_t free_pct{0};
  };
  constexpr std::size_t MAX_CANDIDATES = 16;
  std::size_t target_k = std::min<std::size_t>(opts.max_segments, MAX_CANDIDATES);
  std::array<GcCandidate, MAX_CANDIDATES> candidates{};
  std::size_t cand_count = 0;

  auto is_active_head_seg = [&](std::uint64_t range_lo, std::uint64_t range_hi) noexcept {
    for (const StreamHead& h : m_stream_heads) {
      if (h.active && h.seg_start < range_hi && h.seg_end > range_lo) {
        return true;
      }
    }

    return false;
  };

  auto consider_segment = [&](std::uint64_t seg_id, std::uint64_t live) noexcept {
    if (seg_id < first_seg || seg_id > last_seg) {
      return;
    }

    std::uint64_t range_lo = std::max(data_start, seg_id * seg_blks);
    std::uint64_t range_hi = std::min(slots[2], (seg_id + 1) * seg_blks);
    if (range_lo >= range_hi) {
      return;
    }

    if (is_active_head_seg(range_lo, range_hi)) {
      return;
    }

    std::uint64_t seg_span = range_hi - range_lo;
    if (live == 0 || live >= seg_span) {
      return;
    }

    std::uint64_t free_pct = ((seg_span - live) * 100ull) / seg_span;
    if (free_pct < opts.min_free_percent) {
      return;
    }

    std::size_t pos = cand_count;
    if (cand_count < target_k) {
      ++cand_count;
    } else if (free_pct < candidates[target_k - 1].free_pct ||
               (free_pct == candidates[target_k - 1].free_pct &&
                seg_id >= candidates[target_k - 1].seg_id)) {
      return;
    } else {
      pos = target_k - 1;
    }

    while (pos > 0 &&
           (free_pct > candidates[pos - 1].free_pct ||
            (free_pct == candidates[pos - 1].free_pct && seg_id < candidates[pos - 1].seg_id))) {
      candidates[pos] = candidates[pos - 1];
      --pos;
    }

    candidates[pos] = GcCandidate{seg_id, free_pct};
  };

  std::array<std::uint64_t, 8> live_win{};
  std::uint64_t win_base = first_seg;
  std::uint64_t last_lba = 0;

  auto advance_window_to = [&](std::uint64_t target_seg) noexcept {
    while (win_base < target_seg && win_base <= last_seg) {
      bool any_pending = false;
      for (std::uint64_t v : live_win) {
        if (v != 0) {
          any_pending = true;
          break;
        }
      }

      if (!any_pending) {
        win_base = std::min(target_seg, last_seg + 1);
        break;
      }

      consider_segment(win_base, live_win[0]);
      for (std::size_t i = 0; i + 1 < live_win.size(); ++i) {
        live_win[i] = live_win[i + 1];
      }

      live_win[live_win.size() - 1] = 0;
      ++win_base;
    }
  };

  RmapKey rlo{.physical_lba = data_start};
  RmapKey rhi{
      .physical_lba = slots[2] - 1,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
  };
  m_rmap.range(rlo, rhi, [&](const RmapKey& rk, const std::uint32_t& phys_blks) noexcept {
    // Count each shared physical extent once even when multiple reflinked owners exist.
    if (rk.physical_lba == last_lba || phys_blks == 0) {
      return true;
    }

    last_lba = rk.physical_lba;
    std::uint64_t ov_lo = std::max(rk.physical_lba, data_start);
    std::uint64_t ov_hi = std::min(rk.physical_lba + phys_blks, slots[2]);
    if (ov_lo >= ov_hi) {
      return true;
    }

    std::uint64_t s0 = ov_lo / seg_blks;
    advance_window_to(s0);

    std::uint64_t pos = ov_lo;
    while (pos < ov_hi) {
      std::uint64_t sid = pos / seg_blks;
      std::uint64_t seg_end = (sid + 1) * seg_blks;
      std::uint64_t chunk_end = std::min(ov_hi, seg_end);
      std::uint64_t off = sid - win_base;
      if (off < live_win.size()) {
        live_win[off] += (chunk_end - pos);
      }

      pos = chunk_end;
    }

    return true;
  });

  advance_window_to(last_seg + 1);
  stats.segments_scanned = (last_seg - first_seg) + 1;
  m_gc_cursor_seg = (last_seg >= first_seg) ? ((win_base > last_seg) ? first_seg : win_base) : 0;

  if (cand_count == 0) {
    return stats;
  }

  std::array<std::uint64_t, 64> evacuated_segs{};
  std::size_t evacuated_count = 0;

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t next_gen = m_sb.generation + 1;
  std::uint64_t remaining_budget = opts.max_relocate_blocks;

  for (std::size_t ci = 0;
       ci < cand_count && stats.segments_evacuated < opts.max_segments && remaining_budget > 0;
       ++ci) {
    std::uint64_t seg_id = candidates[ci].seg_id;
    std::uint64_t range_lo = std::max(data_start, seg_id * seg_blks);
    std::uint64_t range_hi = std::min(slots[2], (seg_id + 1) * seg_blks);
    if (range_lo >= range_hi) {
      continue;
    }

    AllocExcludeGuard excl{*this, range_lo, range_hi};
    for (SmallFileSlab& slab : m_small_slabs) {
      if (slab.active && slab.base_lba < range_hi && slab.base_lba + slab.total_blocks > range_lo) {
        slab.active = false;
      }
    }

    std::uint64_t before_blocks = stats.blocks_relocated;
    if (auto r = evacuate_range_locked(range_lo, range_hi, next_gen, remaining_budget,
                                       opts.relocate_metadata, stats);
        !r) {
      return std::unexpected(r.error());
    }

    std::uint64_t delta = stats.blocks_relocated - before_blocks;
    if (delta > 0) {
      ++stats.segments_evacuated;
      if (evacuated_count < evacuated_segs.size()) {
        evacuated_segs[evacuated_count++] = seg_id;
      }

      remaining_budget = (delta >= remaining_budget) ? 0 : (remaining_budget - delta);
    }

    if (stats.budget_exhausted) {
      break;
    }
  }

  if (stats.blocks_relocated > 0 && opts.checkpoint) {
    if (auto r = checkpoint_epoch_locked(next_gen); !r) {
      return std::unexpected(r.error());
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  if (opts.checkpoint && m_active_snap_count == 0) {
    for (std::size_t i = 0; i < evacuated_count; ++i) {
      if (segment_live_blocks(evacuated_segs[i]) == 0) {
        reset_segment_zone_best_effort(evacuated_segs[i]);
      }
    }
  }

  return stats;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<ShrinkStats> Volume<Dev, Cache, Rt>::shrink_volume(std::uint64_t new_total_blocks) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (new_total_blocks < MIN_VOLUME_BLOCKS || new_total_blocks >= m_total_blocks) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto old_slots = superblock_slot_lbas(m_total_blocks);
  auto new_slots = superblock_slot_lbas(new_total_blocks);
  std::uint64_t wal_end = m_sb.wal_ring_start_lba + m_sb.wal_ring_blocks;
  if (new_slots[1] <= wal_end || new_slots[2] <= new_slots[1] + 1) {
    return std::unexpected(FsError::InvalidArgument);
  }

  // Ensure no immutable snapshot pins blocks at new_slots[1] or in [new_slots[2], m_total_blocks).
  if (m_active_snap_count > 0 && !m_sb.snap_root.empty()) {
    ExtentMap<Cache> snap_blocks{m_cache};
    FsError snap_err = FsError::Ok;
    Key sn_lo = snapshot_key(0);
    Key sn_hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    auto sc = m_tree.scan_range(
        m_sb.snap_root, sn_lo, sn_hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
            snap_err = FsError::CorruptNode;
            return false;
          }

          SnapshotVal sv{};
          std::memcpy(&sv, dec->second.data(), sizeof(sv));
          if (auto r = collect_tree_blocks(sv.main_root, snap_blocks, nullptr); !r) {
            snap_err = r.error();
            return false;
          }

          return true;
        });
    if (!sc) {
      return std::unexpected(sc.error());
    }

    if (snap_err != FsError::Ok) {
      return std::unexpected(snap_err);
    }

    bool pinned_in_tail = false;
    snap_blocks.for_each([&](const std::uint64_t& lba, const std::uint64_t& len) noexcept {
      if (lba + len > new_slots[2] || (lba <= new_slots[1] && lba + len > new_slots[1])) {
        pinned_in_tail = true;
        return false;
      }

      return true;
    });
    if (pinned_in_tail) {
      return std::unexpected(FsError::InvalidArgument);
    }
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t old_total = m_total_blocks;
  std::uint64_t next_gen = m_sb.generation + 1;
  GcStats gc_st{};

  {
    // Exclude both the shrunk tail [new_slots[2], old_total) and the new midpoint SB new_slots[1].
    AllocExcludeGuard excl{*this, new_slots[2], old_total, new_slots[1]};
    m_stream_heads = {};
    m_small_slabs = {};

    if (auto r = evacuate_range_locked(new_slots[1], new_slots[1] + 1, next_gen,
                                       std::numeric_limits<std::uint64_t>::max(), true, gc_st);
        !r) {
      return std::unexpected(r.error());
    }

    if (auto r = evacuate_range_locked(new_slots[2], old_total, next_gen,
                                       std::numeric_limits<std::uint64_t>::max(), true, gc_st);
        !r) {
      return std::unexpected(r.error());
    }

    if (auto r = flush_refcounts_to_tree(next_gen); !r) {
      return std::unexpected(r.error());
    }

    std::uint64_t nblks = node_block_count();
    if (!m_sb.alloc_root.empty()) {
      auto walked = m_tree.for_each_node(
          m_sb.alloc_root,
          [this, nblks](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
            return free_blocks(lba, nblks, gen, /*committed_data=*/true, /*snapshot_aware=*/false);
          });
      if (!walked) {
        return std::unexpected(walked.error());
      }
    }

    // Quarantine old device_table_ptr nodes and rebuild strictly inside the new volume geometry.
    if (!m_sb.device_table_ptr.empty()) {
      auto walked = m_tree.for_each_node(
          m_sb.device_table_ptr,
          [this, nblks](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
            return free_blocks(lba, nblks, gen, /*committed_data=*/true, /*snapshot_aware=*/false);
          });
      if (!walked) {
        return std::unexpected(walked.error());
      }
    }

    // Quarantine old rmap_root nodes and rebuild strictly inside the new volume geometry.
    if (!m_sb.rmap_root.empty()) {
      auto walked = m_tree.for_each_node(
          m_sb.rmap_root,
          [this, nblks](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
            return free_blocks(lba, nblks, gen, /*committed_data=*/true, /*snapshot_aware=*/false);
          });
      if (!walked) {
        return std::unexpected(walked.error());
      }
    }

    auto new_rmap_root = build_rmap_tree(next_gen);
    if (!new_rmap_root) {
      return std::unexpected(new_rmap_root.error());
    }

    DeviceDescriptor dev0{};
    if (m_devices.get(0, dev0)) {
      dev0.total_blocks = new_total_blocks;
      if (!m_devices.insert(0, dev0)) {
        return std::unexpected(FsError::OutOfMemory);
      }
    }

    auto new_device_root = build_device_table_tree(next_gen);
    if (!new_device_root) {
      return std::unexpected(new_device_root.error());
    }

    // Build persisted free-extent tree strictly below new_slots[2] and excluding new_slots[1].
    ExtentMap<Cache> persisted_frees{m_cache};
    if (auto r = persisted_frees.clone_from(m_reusable_frees); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = persisted_frees.merge_from(m_deferred_frees); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = persisted_frees.merge_from(m_tx_frees); !r) {
      return std::unexpected(r.error());
    }

    if (old_slots[1] != new_slots[1] && old_slots[1] < new_slots[2]) {
      if (auto r = persisted_frees.insert(old_slots[1], 1); !r) {
        return std::unexpected(r.error());
      }
    }

    if (auto r = persisted_frees.carve(new_slots[1], 1); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = persisted_frees.carve(new_slots[2], old_total - new_slots[2]); !r) {
      return std::unexpected(r.error());
    }

    auto new_alloc_root = build_alloc_tree(persisted_frees, next_gen);
    if (!new_alloc_root) {
      return std::unexpected(new_alloc_root.error());
    }

    // Build post-commit reusable set (new_alloc_root nodes were carved from m_reusable_frees).
    ExtentMap<Cache> post_shrink_reusable{m_cache};
    if (auto r = post_shrink_reusable.clone_from(m_reusable_frees); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = post_shrink_reusable.merge_from(m_deferred_frees); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = post_shrink_reusable.merge_from(m_tx_frees); !r) {
      return std::unexpected(r.error());
    }

    if (old_slots[1] != new_slots[1] && old_slots[1] < new_slots[2]) {
      if (auto r = post_shrink_reusable.insert(old_slots[1], 1); !r) {
        return std::unexpected(r.error());
      }
    }

    if (auto r = post_shrink_reusable.carve(new_slots[1], 1); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = post_shrink_reusable.carve(new_slots[2], old_total - new_slots[2]); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = m_block_cache.flush_dirty(); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = flush_all_devices(); !r) {
      return std::unexpected(r.error());
    }

    std::uint64_t new_next_alloc = std::min(m_sb.next_alloc_lba, new_slots[2]);
    std::uint64_t new_bump_free =
        (new_next_alloc < new_slots[2])
            ? (new_slots[2] - new_next_alloc - (new_next_alloc <= new_slots[1] ? 1 : 0))
            : 0;

    SuperBlock next_sb = m_sb;
    next_sb.generation = next_gen;
    next_sb.total_sectors = new_total_blocks;
    next_sb.total_segments = std::max<std::uint64_t>(
        1, new_total_blocks / std::max<std::uint64_t>(1, next_sb.segment_sectors));
    next_sb.reserved_meta_segs = std::max<std::uint64_t>(1, (next_sb.total_segments * 4) / 100);
    next_sb.next_alloc_lba = new_next_alloc;
    next_sb.alloc_root = *new_alloc_root;
    next_sb.device_table_ptr = *new_device_root;
    next_sb.rmap_root = *new_rmap_root;
    next_sb.last_global_lsn = m_next_lsn;
    next_sb.wal_head_lsn = m_next_lsn;
    next_sb.free_block_count = new_bump_free + post_shrink_reusable.total_blocks();
    next_sb.sb_checksum = compute_superblock_checksum(next_sb);

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::memcpy(page.data(), &next_sb, sizeof(next_sb));
    // Write backup slots before primary slot 0 for crash-safe geometry commit.
    for (std::size_t i = new_slots.size(); i > 0; --i) {
      if (auto r = write_block(new_slots[i - 1], page.span(), /*fua=*/true); !r) {
        return std::unexpected(r.error());
      }
    }

    if (auto r = m_dev.flush(); !r) {
      return std::unexpected(r.error());
    }

    m_total_blocks = new_total_blocks;
    m_reserved_blocks = compute_reserved_blocks(new_total_blocks, 4);
    m_sb = next_sb;
    m_devices_dirty = false;
    m_rmap_dirty = false;

    m_deferred_frees.for_each(
        [this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
          m_block_cache.invalidate(lba, count);
          return true;
        });
    m_tx_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
      m_block_cache.invalidate(lba, count);
      return true;
    });
    m_block_cache.invalidate(new_total_blocks, old_total - new_total_blocks);

    m_reusable_frees = std::move(post_shrink_reusable);
    m_deferred_frees.reset();
    m_tx_frees.reset();
    reset_alloc_groups();
    configure_wal_shards();
    m_dirty = false;
    m_dirty_since_ns = 0;
    m_dirty_timer_armed = false;
  }

  // Best-effort TRIM on the vacated tail region (uses old_total sector bounds on device).
  if (auto spb = sectors_per_block(); spb && old_total > new_total_blocks) {
    std::uint64_t sec_lba = new_total_blocks * std::uint64_t{*spb};
    std::uint64_t sec_cnt = (old_total - new_total_blocks) * std::uint64_t{*spb};
    if (sec_cnt <= std::numeric_limits<std::uint32_t>::max()) {
      (void)m_dev.discard(sec_lba, static_cast<std::uint32_t>(sec_cnt));
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return ShrinkStats{
      .old_total_blocks = old_total,
      .new_total_blocks = new_total_blocks,
      .extents_relocated = gc_st.extents_relocated,
      .blocks_relocated = gc_st.blocks_relocated,
      .metadata_nodes_relocated = gc_st.metadata_nodes_relocated,
  };
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<TreePtr> Volume<Dev, Cache, Rt>::build_rmap_tree(std::uint64_t next_gen) noexcept {
  TreeAllocator alloc{*this, AllocClass::Reclaim, false, /*snapshot_aware=*/false};
  return m_tree.bulk_load_sorted(
      [&](auto&& add_item) noexcept -> Result<void> {
        std::array<RmapDiskEntry, RMAP_ENTRIES_PER_RECORD> chunk{};
        std::size_t fill = 0;
        std::uint64_t chunk_no = 0;
        Result<void> err{};

        RmapKey lo{};
        RmapKey hi{
            .physical_lba = std::numeric_limits<std::uint64_t>::max(),
            .object_id = std::numeric_limits<std::uint64_t>::max(),
            .logical_offset = std::numeric_limits<std::uint64_t>::max(),
            .disambiguator = std::numeric_limits<std::uint16_t>::max(),
        };
        m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
          chunk[fill++] = RmapDiskEntry{
              .physical_lba = rk.physical_lba,
              .object_id = rk.object_id,
              .logical_offset = rk.logical_offset,
              .block_count = blks,
              .disambiguator = rk.disambiguator,
              .reserved = 0,
          };
          if (fill == RMAP_ENTRIES_PER_RECORD) {
            if (auto r = add_item(rmap_chunk_key(chunk_no++),
                                  std::as_bytes(std::span{chunk.data(), fill}));
                !r) {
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
          return add_item(rmap_chunk_key(chunk_no++), std::as_bytes(std::span{chunk.data(), fill}));
        }

        return {};
      },
      next_gen, alloc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::load_rmap_tree() noexcept {
  m_rmap.clear();
  m_rmap_loaded_from_disk = false;
  if (m_sb.rmap_root.empty()) {
    return rebuild_rmap();
  }

  FsError load_err = FsError::Ok;
  Key lo = rmap_chunk_key(0);
  Key hi = rmap_chunk_key(std::numeric_limits<std::uint64_t>::max());
  auto r = m_tree.scan_range(
      m_sb.rmap_root, lo, hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
        if (raw.empty() || (raw.size() % sizeof(RmapDiskEntry)) != 0) {
          load_err = FsError::CorruptNode;
          return false;
        }

        std::size_t n = raw.size() / sizeof(RmapDiskEntry);
        for (std::size_t i = 0; i < n; ++i) {
          RmapDiskEntry e{};
          std::memcpy(&e, raw.data() + i * sizeof(RmapDiskEntry), sizeof(e));
          RmapKey rk{e.physical_lba, e.object_id, e.logical_offset, e.disambiguator};
          if (!m_rmap.insert(rk, e.block_count)) {
            load_err = FsError::OutOfMemory;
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

  m_rmap_dirty = false;
  m_rmap_loaded_from_disk = true;
  return {};
}
}  // namespace orbis

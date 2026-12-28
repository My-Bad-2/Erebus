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
        auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
        if (!dec || !de) {
          return std::unexpected(FsError::CorruptNode);
        }

        if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
          return true;
        }

        const ExtentPtr& ext = de->ext;
        if (ext.physical_lba == 0 || ext.physical_len == 0 ||
            (ext.physical_len % BLOCK_SIZE) != 0) {
          return true;
        }

        bool oom = false;
        for_each_extent_stripe(*de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                        std::uint32_t s_blks) noexcept {
          if (oom || s_lba == 0 || s_blks == 0) {
            return;
          }

          RmapKey rk{
              .physical_lba = s_lba,
              .object_id = k.object_id,
              .logical_offset = k.offset_or_hash,
              .disambiguator = k.disambiguator,
              .device_id = s_dev,
          };
          if (!m_rmap.insert(rk, s_blks)) [[unlikely]] {
            oom = true;
          }
        });
        if (oom) [[unlikely]] {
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

  RmapKey lo{.physical_lba = scan_lo, .device_id = 0};
  RmapKey hi{
      .physical_lba = seg_end > 0 ? (seg_end - 1) : 0,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = 0,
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
Result<void> Volume<Dev, Cache, Rt>::read_stripe_blocks(std::uint16_t dev_id, std::uint64_t lba,
                                                        std::uint32_t phys_blocks,
                                                        std::span<std::byte> dst) noexcept {
  if (dev_id != 0) {
    return read_blocks_on(dev_id, lba, phys_blocks, dst);
  }

  // Read through BlockCache so dirty uncommitted blocks are never read stale from media.
  for (std::uint32_t b = 0; b < phys_blocks; ++b) {
    auto pinned = m_block_cache.get_or_read(lba + b);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    std::memcpy(dst.data() + static_cast<std::size_t>(b) * BLOCK_SIZE, pinned->data(), BLOCK_SIZE);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::repoint_rmap_owners(
    std::uint16_t src_dev, std::uint64_t old_lba, std::uint16_t dst_dev, std::uint64_t new_lba,
    std::uint64_t next_gen, std::optional<DeviceTier> new_tier, std::uint64_t* moved_extents_out,
    bool& snap_pinned_out) noexcept {
  snap_pinned_out = false;
  RmapKey owner_lo{.physical_lba = old_lba, .device_id = src_dev};
  RmapKey owner_hi{
      .physical_lba = old_lba,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = src_dev,
  };

  while (true) {
    std::optional<RmapKey> cur_owner{};
    m_rmap.range(owner_lo, owner_hi, [&](const RmapKey& rk, const std::uint32_t&) noexcept {
      cur_owner = rk;
      return false;
    });
    if (!cur_owner) {
      return {};
    }

    Key ok = extent_key(cur_owner->object_id, cur_owner->logical_offset, cur_owner->disambiguator);
    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> obuf{};
    auto orec = get_main_record(ok, obuf);
    auto ode = orec ? decode_extent_payload(std::span{obuf}.first(orec->second)) : std::nullopt;
    auto osi = ode ? find_extent_stripe_index(*ode, src_dev, old_lba) : std::nullopt;
    if (!orec || !ode || !osi) [[unlikely]] {
      return std::unexpected(orec ? FsError::CorruptNode : orec.error());
    }

    if (m_active_snap_count > 0 && ode->ext.generation < m_max_snap_extent_gen) {
      snap_pinned_out = true;
    }

    if (*osi == 0) {
      ode->ext.device_id = dst_dev;
      ode->ext.physical_lba = new_lba;
      if (new_tier) {
        ode->ext.tier_and_profile = pack_tier_and_profile(*new_tier, extent_redundancy(ode->ext));
      }
    } else {
      ode->replicas[*osi - 1].device_id = dst_dev;
      ode->replicas[*osi - 1].physical_lba = new_lba;
    }

    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
    auto enc_bytes = encode_extent_payload(*ode, enc_buf);
    if (auto pr = put_main_record(ok, enc_bytes, next_gen, AllocClass::Reclaim,
                                  orec->first.val_flags, /*stage_wal=*/false);
        !pr) {
      return pr;
    }

    if (moved_extents_out != nullptr) {
      ++(*moved_extents_out);
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::transfer_refcount_entry(std::uint16_t src_dev,
                                                             std::uint64_t old_lba,
                                                             std::uint16_t dst_dev,
                                                             std::uint64_t new_lba) noexcept {
  RefcountKey old_rk{.device_id = src_dev, .physical_lba = old_lba};
  RefcountVal rv{};
  if (!m_refcounts.get(old_rk, rv) || rv.refcount <= 1) {
    return {};
  }

  RefcountKey new_rk{.device_id = dst_dev, .physical_lba = new_lba};
  (void)m_refcounts.erase(old_rk);
  rv.physical_lba = new_lba;
  if (!m_refcounts.insert(new_rk, rv) || !m_dirty_refcounts.insert(old_rk, 1) ||
      !m_dirty_refcounts.insert(new_rk, 1)) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  m_refcounts_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::evacuate_data_range_locked(
    std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t next_gen,
    std::uint64_t max_blocks_budget, std::uint64_t& moved_this_call, GcStats& stats,
    std::uint16_t device_id) noexcept {
  std::uint64_t scan_lo =
      range_lo >= MAX_STORED_EXTENT_BLOCKS ? (range_lo - MAX_STORED_EXTENT_BLOCKS + 1) : 0;
  RmapKey lo{.physical_lba = scan_lo, .device_id = device_id};
  RmapKey hi{
      .physical_lba = range_hi - 1,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = device_id,
  };

  while (moved_this_call < max_blocks_budget) {
    std::optional<RmapKey> first_owner{};
    std::uint32_t phys_blocks = 0;
    m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
      if (rk.device_id == device_id && rk.physical_lba + blks > range_lo &&
          rk.physical_lba < range_hi) {
        first_owner = rk;
        phys_blocks = blks;
        return false;
      }

      return true;
    });
    if (!first_owner) {
      return {};
    }

    if (phys_blocks == 0 || phys_blocks > MAX_STORED_EXTENT_BLOCKS) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (moved_this_call > 0 && moved_this_call + phys_blocks > max_blocks_budget) {
      stats.budget_exhausted = true;
      return {};
    }

    std::uint64_t old_lba = first_owner->physical_lba;
    Key first_key =
        extent_key(first_owner->object_id, first_owner->logical_offset, first_owner->disambiguator);
    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> first_buf{};
    auto first_rec = get_main_record(first_key, first_buf);
    auto first_de = first_rec ? decode_extent_payload(std::span{first_buf}.first(first_rec->second))
                              : std::nullopt;
    auto first_si =
        first_de ? find_extent_stripe_index(*first_de, device_id, old_lba) : std::nullopt;
    if (!first_rec || !first_de || !first_si) [[unlikely]] {
      return std::unexpected(first_rec ? FsError::CorruptNode : first_rec.error());
    }

    AlignedPage<Cache> raw_buf{m_cache, static_cast<std::size_t>(phys_blocks) * BLOCK_SIZE};
    if (!raw_buf.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (auto rr = read_stripe_blocks(device_id, old_lba, phys_blocks, raw_buf.span()); !rr) {
      return rr;
    }

    // Encrypted extents move verbatim because their AEAD nonce and AAD exclude physical_lba.
    bool is_parity_stripe =
        (*first_si > 0 && extent_redundancy(first_de->ext) == RedundancyProfile::EcRs);
    if (!is_parity_stripe && !erebus::has_flag(first_rec->first.val_flags, ValFlags::Encrypted) &&
        ulib::crypto::Blake3::hash<16>(raw_buf.span().first(first_de->ext.physical_len)) !=
            first_de->ext.checksum) [[unlikely]] {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    auto new_lba = alloc_blocks_on(device_id, phys_blocks, AllocClass::Reclaim, AllocStream::Cold);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto r = write_blocks_on(device_id, *new_lba, phys_blocks, raw_buf.span(), false,
                                 AllocStream::Cold);
        !r) {
      return r;
    }

    bool any_snap_pinned = false;
    if (auto r = repoint_rmap_owners(device_id, old_lba, device_id, *new_lba, next_gen,
                                     std::nullopt, &stats.extents_relocated, any_snap_pinned);
        !r) {
      return r;
    }

    if (auto r = transfer_refcount_entry(device_id, old_lba, device_id, *new_lba); !r) {
      return r;
    }

    if (!any_snap_pinned) {
      if (auto fr = free_blocks_on(device_id, old_lba, phys_blocks, 0, /*check_refcount=*/false);
          !fr) {
        return fr;
      }
    }

    moved_this_call += phys_blocks;
    stats.blocks_relocated += phys_blocks;
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::mark_aux_tree_dirty_in_range(
    const TreePtr& root, std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t nblks,
    bool& dirty_flag, GcStats& stats) noexcept {
  if (root.empty()) {
    return {};
  }

  return m_tree.for_each_node(root, [&](const TreePtr& ptr) noexcept -> Result<void> {
    std::uint64_t pnblks = ptr.primary_block_count();
    if (ptr.lba < range_hi && ptr.lba + pnblks > range_lo) {
      dirty_flag = true;
      m_dirty = true;
      ++stats.metadata_nodes_relocated;
      stats.blocks_relocated += pnblks;
    }

    return {};
  });
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::evacuate_metadata_range_locked(
    std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t next_gen,
    std::uint64_t max_blocks_budget, std::uint64_t& moved_this_call, GcStats& stats) noexcept {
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
    auto new_snap = m_tree.relocate_range(m_sb.snap_root, range_lo, range_hi, next_gen, snap_alloc,
                                          snap_moved, snap_budget);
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

  if (auto r = mark_aux_tree_dirty_in_range(m_sb.rmap_root, range_lo, range_hi, nblks, m_rmap_dirty,
                                            stats);
      !r) {
    return r;
  }

  return mark_aux_tree_dirty_in_range(m_sb.device_table_ptr, range_lo, range_hi, nblks,
                                      m_devices_dirty, stats);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::evacuate_range_locked(std::uint64_t range_lo,
                                                           std::uint64_t range_hi,
                                                           std::uint64_t next_gen,
                                                           std::uint64_t max_blocks_budget,
                                                           bool relocate_metadata, GcStats& stats,
                                                           std::uint16_t device_id) noexcept {
  if (range_lo >= range_hi) {
    return {};
  }

  std::uint64_t moved_this_call = 0;
  if (auto r = evacuate_data_range_locked(range_lo, range_hi, next_gen, max_blocks_budget,
                                          moved_this_call, stats, device_id);
      !r) {
    return r;
  }

  if (device_id == 0 && relocate_metadata && moved_this_call < max_blocks_budget) {
    return evacuate_metadata_range_locked(range_lo, range_hi, next_gen, max_blocks_budget,
                                          moved_this_call, stats);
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

  std::uint16_t target_dev = opts.device_id;
  std::uint64_t data_start = 1;
  std::uint64_t data_end = 0;
  std::uint64_t seg_blks = effective_segment_blocks();

  if (target_dev == 0) {
    auto slots = superblock_slot_lbas(m_total_blocks);
    data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
    data_end = slots[2];
  } else {
    DeviceDescriptor desc{};
    if (!m_devices.get(target_dev, desc)) {
      return std::unexpected(FsError::NotFound);
    }

    data_end = desc.total_blocks;
    seg_blks = std::max<std::uint64_t>(SMALL_FILE_SLAB_BLOCKS,
                                       std::min(effective_segment_blocks(), desc.total_blocks / 4));
  }

  if (data_end <= data_start) {
    return stats;
  }

  std::uint64_t first_seg = data_start / seg_blks;
  std::uint64_t last_seg = (data_end - 1) / seg_blks;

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
    if (target_dev != 0) {
      return false;
    }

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
    std::uint64_t range_hi = std::min(data_end, (seg_id + 1) * seg_blks);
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

  RmapKey rlo{.physical_lba = data_start, .device_id = target_dev};
  RmapKey rhi{
      .physical_lba = data_end - 1,
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = target_dev,
  };
  m_rmap.range(rlo, rhi, [&](const RmapKey& rk, const std::uint32_t& phys_blks) noexcept {
    // Count each shared physical extent once even when multiple reflinked owners exist.
    if (rk.physical_lba == last_lba || phys_blks == 0) {
      return true;
    }

    last_lba = rk.physical_lba;
    std::uint64_t ov_lo = std::max(rk.physical_lba, data_start);
    std::uint64_t ov_hi = std::min(rk.physical_lba + phys_blks, data_end);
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
    std::uint64_t range_hi = std::min(data_end, (seg_id + 1) * seg_blks);
    if (range_lo >= range_hi) {
      continue;
    }

    AllocExcludeGuard excl{*this, range_lo, range_hi, 0, target_dev};
    if (target_dev == 0) {
      for (SmallFileSlab& slab : m_small_slabs) {
        if (slab.active && slab.base_lba < range_hi &&
            slab.base_lba + slab.total_blocks > range_lo) {
          slab.active = false;
        }
      }
    }

    std::uint64_t before_blocks = stats.blocks_relocated;
    if (auto r =
            evacuate_range_locked(range_lo, range_hi, next_gen, remaining_budget,
                                  target_dev == 0 && opts.relocate_metadata, stats, target_dev);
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

  if (target_dev == 0 && opts.checkpoint && m_active_snap_count == 0) {
    for (std::size_t i = 0; i < evacuated_count; ++i) {
      if (segment_live_blocks(evacuated_segs[i]) == 0) {
        reset_segment_zone_best_effort(evacuated_segs[i]);
      }
    }
  }

  return stats;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::check_snapshots_overlap_resize(
    std::uint64_t new_mid_slot, std::optional<std::uint64_t> tail_limit) noexcept {
  if (m_active_snap_count == 0 || m_sb.snap_root.empty()) {
    return {};
  }

  ExtentMap<Cache> snap_blocks{m_cache};
  FsError snap_err = FsError::Ok;
  auto sc = m_tree.scan_range(
      m_sb.snap_root, snapshot_key(0), snapshot_key(std::numeric_limits<std::uint32_t>::max()),
      [&](const Key&, std::span<const std::byte> raw) noexcept {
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
    return sc;
  }

  if (snap_err != FsError::Ok) {
    return std::unexpected(snap_err);
  }

  bool pinned = false;
  snap_blocks.for_each([&](const std::uint64_t& lba, const std::uint64_t& len) noexcept {
    bool hit_mid = (lba <= new_mid_slot && lba + len > new_mid_slot);
    bool hit_tail = tail_limit && (lba + len > *tail_limit);
    if (hit_mid || hit_tail) {
      pinned = true;
      return false;
    }

    return true;
  });
  return pinned ? Result<void>{std::unexpected(FsError::InvalidArgument)} : Result<void>{};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::commit_volume_resize_locked(
    std::uint64_t old_total, std::uint64_t new_total_blocks,
    std::span<const std::uint64_t, 3> old_slots, std::span<const std::uint64_t, 3> new_slots,
    std::uint64_t next_gen, bool is_shrink) noexcept {
  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return r;
  }

  std::uint64_t nblks = node_block_count();
  for (const TreePtr* root : {&m_sb.alloc_root, &m_sb.device_table_ptr, &m_sb.rmap_root}) {
    if (root->empty()) {
      continue;
    }

    auto walked = m_tree.for_each_node(*root, [this](const TreePtr& ptr) noexcept -> Result<void> {
      if (auto r = free_blocks(ptr.lba, ptr.primary_block_count(), ptr.generation,
                               /*committed_data=*/true, /*snapshot_aware=*/false);
          !r) {
        return r;
      }

      if (ptr.is_cross_dev_dup()) {
        return free_blocks_on(ptr.mirror_device_id, ptr.mirror_lba, 1, /*ext_gen=*/0,
                              /*check_refcount=*/false);
      }

      return {};
    });
    if (!walked) {
      return walked;
    }
  }
  (void)nblks;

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

  auto build_free_set = [&](ExtentMap<Cache>& dst) noexcept -> Result<void> {
    if (auto r = dst.clone_from(m_reusable_frees); !r) {
      return r;
    }

    if (auto r = dst.merge_from(m_deferred_frees); !r) {
      return r;
    }

    if (auto r = dst.merge_from(m_tx_frees); !r) {
      return r;
    }

    std::uint64_t mid_bound = is_shrink ? new_slots[2] : m_sb.next_alloc_lba;
    if (old_slots[1] != new_slots[1] && old_slots[1] < mid_bound) {
      if (auto r = dst.insert(old_slots[1], 1); !r) {
        return r;
      }
    }

    if (auto r = dst.carve(new_slots[1], 1); !r) {
      return r;
    }

    if (is_shrink) {
      return dst.carve(new_slots[2], old_total - new_slots[2]);
    }

    return {};
  };

  ExtentMap<Cache> persisted_frees{m_cache};
  if (auto r = build_free_set(persisted_frees); !r) {
    return r;
  }

  auto new_alloc_root = build_alloc_tree(persisted_frees, next_gen);
  if (!new_alloc_root) {
    return std::unexpected(new_alloc_root.error());
  }

  ExtentMap<Cache> post_reusable{m_cache};
  if (auto r = build_free_set(post_reusable); !r) {
    return r;
  }

  if (auto r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (auto r = flush_all_devices(); !r) {
    return r;
  }

  std::uint64_t new_next_alloc =
      is_shrink ? std::min(m_sb.next_alloc_lba, new_slots[2]) : m_sb.next_alloc_lba;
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
  next_sb.free_block_count = new_bump_free + post_reusable.total_blocks();
  next_sb.sb_checksum = compute_superblock_checksum(next_sb);

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(page.data(), &next_sb, sizeof(next_sb));
  if (is_shrink) {
    for (std::size_t i = new_slots.size(); i > 0; --i) {
      if (auto r = write_block(new_slots[i - 1], page.span(), /*fua=*/true); !r) {
        return r;
      }
    }
  } else {
    auto spb = sectors_per_block();
    if (!spb) {
      return std::unexpected(spb.error());
    }

    // Write backup slots (including new tail slot past old_total) directly before slot 0.
    for (std::size_t i = new_slots.size(); i > 0; --i) {
      std::uint64_t sec_lba = new_slots[i - 1] * std::uint64_t{*spb};
      if (auto r = m_dev.write_sectors(sec_lba, *spb, page.span(), /*fua=*/true); !r) {
        return r;
      }
    }
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  write_secondary_superblocks(page.span());

  m_total_blocks = new_total_blocks;
  m_reserved_blocks = compute_reserved_blocks(new_total_blocks, 4);
  m_sb = next_sb;
  m_devices_dirty = false;
  m_rmap_dirty = false;

  m_deferred_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    return true;
  });
  m_tx_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    return true;
  });
  if (is_shrink) {
    m_block_cache.invalidate(new_total_blocks, old_total - new_total_blocks);
  } else {
    m_block_cache.invalidate(new_slots[1], 1);
    if (old_slots[1] != new_slots[1]) {
      m_block_cache.invalidate(old_slots[1], 1);
    }
  }

  m_reusable_frees = std::move(post_reusable);
  m_deferred_frees.reset();
  m_tx_frees.reset();
  reset_alloc_groups();
  configure_wal_shards();
  m_dirty = false;
  m_dirty_since_ns = 0;
  m_dirty_timer_armed = false;
  return {};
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

  if (auto r = check_snapshots_overlap_resize(new_slots[1], new_slots[2]); !r) {
    return std::unexpected(r.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t old_total = m_total_blocks;
  std::uint64_t next_gen = m_sb.generation + 1;
  GcStats gc_st{};
  {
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

    if (auto r = commit_volume_resize_locked(old_total, new_total_blocks, old_slots, new_slots,
                                             next_gen, /*is_shrink=*/true);
        !r) {
      return std::unexpected(r.error());
    }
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
Result<GrowStats> Volume<Dev, Cache, Rt>::grow_volume(std::uint64_t new_total_blocks) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  auto spb = sectors_per_block();
  if (!spb) {
    return std::unexpected(spb.error());
  }

  std::uint64_t dev_blocks = m_dev.total_sectors() / std::uint64_t{*spb};
  if (new_total_blocks == 0) {
    new_total_blocks = dev_blocks;
  }

  if (new_total_blocks <= m_total_blocks) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (new_total_blocks > dev_blocks) {
    return std::unexpected(FsError::OutOfBounds);
  }

  auto old_slots = superblock_slot_lbas(m_total_blocks);
  auto new_slots = superblock_slot_lbas(new_total_blocks);
  if (new_slots[1] < old_slots[2]) {
    if (auto r = check_snapshots_overlap_resize(new_slots[1], std::nullopt); !r) {
      return std::unexpected(r.error());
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
    AllocExcludeGuard excl{*this, old_slots[2], new_total_blocks, new_slots[1], 0};
    m_stream_heads = {};
    m_small_slabs = {};

    if (new_slots[1] < old_slots[2]) {
      if (auto r = evacuate_range_locked(new_slots[1], new_slots[1] + 1, next_gen,
                                         std::numeric_limits<std::uint64_t>::max(), true, gc_st, 0);
          !r) {
        return std::unexpected(r.error());
      }
    }

    if (auto r = commit_volume_resize_locked(old_total, new_total_blocks, old_slots, new_slots,
                                             next_gen, /*is_shrink=*/false);
        !r) {
      return std::unexpected(r.error());
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return GrowStats{
      .old_total_blocks = old_total,
      .new_total_blocks = new_total_blocks,
      .blocks_added = new_total_blocks - old_total,
      .metadata_nodes_relocated = gc_st.metadata_nodes_relocated,
      .extents_relocated = gc_st.extents_relocated,
  };
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::optional<std::uint16_t> Volume<Dev, Cache, Rt>::pick_evacuation_target(
    std::uint16_t src_dev, const DecodedExtent& de) const noexcept {
  std::optional<std::uint16_t> distinct{};
  std::optional<std::uint16_t> fallback{};
  m_devices.range(0, std::numeric_limits<std::uint16_t>::max(),
                  [&](const std::uint16_t& id, const DeviceDescriptor& d) noexcept {
                    if (id == src_dev || d.state != DeviceState::Online) {
                      return true;
                    }

                    if (!fallback) {
                      fallback = id;
                    }

                    if (!extent_uses_device(de, id)) {
                      distinct = id;
                      return false;
                    }

                    return true;
                  });
  return distinct ? distinct : fallback;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::read_or_recover_evac_stripe(
    std::uint16_t device_id, const DeviceDescriptor& src_desc, std::uint64_t owner_ino,
    std::uint64_t owner_off, std::uint64_t old_lba, std::uint32_t phys_blocks,
    const DecodedExtent& de, ValFlags flags, bool is_parity,
    std::span<std::byte> raw_buf) noexcept {
  if (src_desc.state != DeviceState::Offline &&
      read_blocks_on(device_id, old_lba, phys_blocks, raw_buf)) {
    if (is_parity || erebus::has_flag(flags, ValFlags::Encrypted) ||
        ulib::crypto::Blake3::hash<16>(raw_buf.first(de.ext.physical_len)) == de.ext.checksum) {
      return true;
    }
  }

  if (!is_parity && de.is_cross_device()) {
    // Recover primary or mirror raw bytes from surviving cross-device replicas.
    return read_and_heal_extent_raw(owner_ino, owner_off, de, flags, raw_buf,
                                    /*bypass_cache=*/true, /*decrypt_output=*/false)
        .has_value();
  }

  if (!is_parity || phys_blocks != 1) {
    return false;
  }

  std::uint32_t data_blks = de.data_blocks();
  AlignedPage<Cache> data_buf{m_cache, static_cast<std::size_t>(data_blks) * BLOCK_SIZE};
  if (!data_buf.valid() ||
      !read_blocks_on(de.ext.device_id, de.ext.physical_lba, data_blks, data_buf.span())) {
    return false;
  }

  std::memset(raw_buf.data(), 0, raw_buf.size());
  auto pspan = raw_buf.template first<BLOCK_SIZE>();
  for (std::uint32_t b = 0; b < data_blks; ++b) {
    auto blk = data_buf.span().subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
    xor_block_inplace(pspan, blk.template first<BLOCK_SIZE>());
  }

  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::relocate_device_meta_mirrors_locked(
    std::uint16_t device_id, std::uint64_t next_gen) noexcept {
  if (!m_dup_meta || device_id == 0) {
    return {};
  }

  std::uint64_t moved = 0;
  TreeAllocator main_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/true};
  auto new_main =
      m_tree.relocate_mirror_device(m_sb.main_root, device_id, next_gen, main_alloc, moved);
  if (!new_main) {
    return std::unexpected(new_main.error());
  }

  m_sb.main_root = *new_main;
  if (moved > 0) {
    m_dirty = true;
  }

  if (!m_sb.snap_root.empty()) {
    ulib::Vector<SnapshotVal> snaps_to_update{};
    FsError scan_err = FsError::Ok;
    auto sc = m_tree.scan_range(m_sb.snap_root, snapshot_key(0),
                                snapshot_key(std::numeric_limits<std::uint32_t>::max()),
                                [&](const Key&, std::span<const std::byte> raw) noexcept {
                                  auto dec = decode_val(raw);
                                  if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                                    scan_err = FsError::CorruptNode;
                                    return false;
                                  }

                                  SnapshotVal sv{};
                                  std::memcpy(&sv, dec->second.data(), sizeof(sv));
                                  auto hit = m_tree.has_mirror_on_device(sv.main_root, device_id);
                                  if (!hit) {
                                    scan_err = hit.error();
                                    return false;
                                  }

                                  if (*hit && !snaps_to_update.push_back(sv)) {
                                    scan_err = FsError::OutOfMemory;
                                    return false;
                                  }

                                  return true;
                                });
    if (!sc) {
      return sc;
    }

    if (scan_err != FsError::Ok) {
      return std::unexpected(scan_err);
    }

    TreeAllocator snap_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
    for (SnapshotVal& sv : snaps_to_update) {
      std::uint64_t smoved = 0;
      auto updated =
          m_tree.relocate_mirror_device(sv.main_root, device_id, next_gen, snap_alloc, smoved);
      if (!updated) {
        return std::unexpected(updated.error());
      }

      sv.main_root = *updated;
      std::array<std::byte, sizeof(ValHeader) + sizeof(SnapshotVal)> encoded{};
      ValHeader vh{.record_version = RECORD_VERSION,
                   .val_flags = ValFlags::None,
                   .payload_len = sizeof(SnapshotVal)};
      std::memcpy(encoded.data(), &vh, sizeof(vh));
      std::memcpy(encoded.data() + sizeof(vh), &sv, sizeof(sv));
      auto new_snap_root =
          m_tree.put(m_sb.snap_root, snapshot_key(sv.snap_id), encoded, next_gen, snap_alloc);
      if (!new_snap_root) {
        return std::unexpected(new_snap_root.error());
      }

      m_sb.snap_root = *new_snap_root;
      m_dirty = true;
    }

    std::uint64_t sr_moved = 0;
    auto new_snap_root =
        m_tree.relocate_mirror_device(m_sb.snap_root, device_id, next_gen, snap_alloc, sr_moved);
    if (!new_snap_root) {
      return std::unexpected(new_snap_root.error());
    }

    m_sb.snap_root = *new_snap_root;
    if (sr_moved > 0) {
      m_dirty = true;
    }
  }

  m_devices_dirty = true;
  m_rmap_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<DeviceEvacuateStats> Volume<Dev, Cache, Rt>::evacuate_device(
    std::uint16_t device_id, std::uint64_t max_blocks) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (device_id == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  DeviceDescriptor src_desc{};
  if (!m_devices.get(device_id, src_desc)) {
    return std::unexpected(FsError::NotFound);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  if (src_desc.state == DeviceState::Online) {
    src_desc.state = DeviceState::Draining;
    if (!m_devices.insert(device_id, src_desc)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    refresh_device_caches();
    m_devices_dirty = true;
    m_dirty = true;
  }

  DeviceEvacuateStats stats{.device_id = device_id};
  std::uint64_t next_gen = m_sb.generation + 1;
  RmapKey dlo{.physical_lba = 0, .device_id = device_id};
  RmapKey dhi{
      .physical_lba = std::numeric_limits<std::uint64_t>::max(),
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = device_id,
  };

  while (max_blocks == 0 || stats.blocks_relocated < max_blocks) {
    std::optional<RmapKey> first_owner{};
    std::uint32_t phys_blocks = 0;
    m_rmap.range(dlo, dhi, [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
      if (rk.device_id == device_id) {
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

    std::uint64_t old_lba = first_owner->physical_lba;
    Key first_key =
        extent_key(first_owner->object_id, first_owner->logical_offset, first_owner->disambiguator);
    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> first_buf{};
    auto first_rec = get_main_record(first_key, first_buf);
    auto first_de = first_rec ? decode_extent_payload(std::span{first_buf}.first(first_rec->second))
                              : std::nullopt;
    auto first_si =
        first_de ? find_extent_stripe_index(*first_de, device_id, old_lba) : std::nullopt;
    if (!first_rec || !first_de || !first_si) [[unlikely]] {
      return std::unexpected(first_rec ? FsError::CorruptNode : first_rec.error());
    }

    auto target_dev = pick_evacuation_target(device_id, *first_de);
    if (!target_dev) {
      return std::unexpected(FsError::NoSpace);
    }

    AlignedPage<Cache> raw_buf{m_cache, static_cast<std::size_t>(phys_blocks) * BLOCK_SIZE};
    if (!raw_buf.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    bool is_parity = (*first_si > 0 && extent_redundancy(first_de->ext) == RedundancyProfile::EcRs);
    if (!read_or_recover_evac_stripe(device_id, src_desc, first_owner->object_id,
                                     first_owner->logical_offset, old_lba, phys_blocks, *first_de,
                                     first_rec->first.val_flags, is_parity, raw_buf.span())) {
      return std::unexpected(FsError::IoError);
    }

    auto new_lba =
        alloc_blocks_on(*target_dev, phys_blocks, AllocClass::Reclaim, AllocStream::Cold);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto w = write_blocks_on(*target_dev, *new_lba, phys_blocks, raw_buf.span(), false,
                                 AllocStream::Cold);
        !w) {
      return std::unexpected(w.error());
    }

    bool any_snap_pinned = false;
    if (auto r = repoint_rmap_owners(device_id, old_lba, *target_dev, *new_lba, next_gen,
                                     std::nullopt, &stats.extents_relocated, any_snap_pinned);
        !r) {
      return std::unexpected(r.error());
    }

    if (auto r = transfer_refcount_entry(device_id, old_lba, *target_dev, *new_lba); !r) {
      return std::unexpected(r.error());
    }

    if (!any_snap_pinned && src_desc.state != DeviceState::Offline) {
      if (auto fr = free_blocks_on(device_id, old_lba, phys_blocks, 0, /*check_refcount=*/false);
          !fr) {
        return std::unexpected(fr.error());
      }
    }

    stats.blocks_relocated += phys_blocks;
  }

  m_rmap.range(dlo, dhi, [&](const RmapKey& rk, const std::uint32_t&) noexcept {
    if (rk.device_id == device_id) {
      ++stats.remaining_extents;
    }

    return true;
  });
  stats.completed = (stats.remaining_extents == 0);

  if (stats.completed && m_dup_meta) {
    AllocExcludeGuard excl{*this, 0, 0, 0, device_id};
    if (auto mr = relocate_device_meta_mirrors_locked(device_id, next_gen); !mr) {
      return std::unexpected(mr.error());
    }

    if (auto r = checkpoint_epoch_locked(next_gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return stats;
  }

  if (auto r = checkpoint_epoch_locked(next_gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return stats;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::remove_device(std::uint16_t device_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (device_id == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  DeviceDescriptor desc{};
  if (!m_devices.get(device_id, desc)) {
    return std::unexpected(FsError::NotFound);
  }

  RmapKey dlo{.physical_lba = 0, .device_id = device_id};
  RmapKey dhi{
      .physical_lba = std::numeric_limits<std::uint64_t>::max(),
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = device_id,
  };
  bool still_used = false;
  m_rmap.range(dlo, dhi, [&](const RmapKey& rk, const std::uint32_t&) noexcept {
    if (rk.device_id == device_id) {
      still_used = true;
      return false;
    }

    return true;
  });
  if (still_used) {
    return std::unexpected(FsError::DirectoryNotEmpty);
  }

  if (m_active_snap_count > 0 && !m_sb.snap_root.empty()) {
    ExtentMap<Cache> live0{m_cache};
    SecondaryExtentSets sec_live{m_cache};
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
          if (auto r = collect_tree_blocks(sv.main_root, live0, nullptr, &sec_live); !r) {
            snap_err = r.error();
            return false;
          }

          return true;
        });
    if (!sc) {
      return sc;
    }

    if (snap_err != FsError::Ok) {
      return std::unexpected(snap_err);
    }

    if (ExtentMap<Cache>* sm = sec_live.find(device_id); sm != nullptr && sm->total_blocks() > 0) {
      return std::unexpected(FsError::DirectoryNotEmpty);
    }
  }

  for (const TreePtr* root : {&m_sb.main_root, &m_sb.alloc_root, &m_sb.snap_root,
                              &m_sb.device_table_ptr, &m_sb.rmap_root}) {
    auto hit = m_tree.has_mirror_on_device(*root, device_id);
    if (!hit) {
      return std::unexpected(hit.error());
    }

    if (*hit) {
      return std::unexpected(FsError::DirectoryNotEmpty);
    }
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  (void)m_devices.erase(device_id);
  SecondaryAllocSlot* slot = nullptr;
  if (m_sec_allocs.get(device_id, slot) && slot != nullptr) {
    (void)m_sec_allocs.erase(device_id);
    slot->~SecondaryAllocSlot();
    m_cache.free_aligned(reinterpret_cast<std::byte*>(slot), sizeof(SecondaryAllocSlot));
  }

  refresh_device_caches();
  m_devices_dirty = true;
  m_dirty = true;

  if (auto r = checkpoint_epoch_locked(m_sb.generation + 1); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::advance_tier_cursor(const RmapKey& cur) noexcept {
  m_tier_cursor_key = cur;
  if (m_tier_cursor_key.disambiguator < std::numeric_limits<std::uint16_t>::max()) {
    ++m_tier_cursor_key.disambiguator;
  } else if (m_tier_cursor_key.logical_offset < std::numeric_limits<std::uint64_t>::max()) {
    m_tier_cursor_key.disambiguator = 0;
    ++m_tier_cursor_key.logical_offset;
  } else if (m_tier_cursor_key.physical_lba < std::numeric_limits<std::uint64_t>::max()) {
    m_tier_cursor_key.disambiguator = 0;
    m_tier_cursor_key.logical_offset = 0;
    ++m_tier_cursor_key.physical_lba;
  } else {
    m_tier_cursor_key = RmapKey{};
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::optional<DeviceTier> Volume<Dev, Cache, Rt>::resolve_desired_tier(std::uint64_t ino) noexcept {
  auto pol = read_storage_policy(ino);
  if (pol && *pol) {
    if (erebus::has_flag((*pol)->mask, PolicyFieldMask::Tier)) {
      return (*pol)->target_tier;
    }

    if (erebus::has_flag((*pol)->mask, PolicyFieldMask::Stream)) {
      return ((*pol)->preferred_stream == AllocStream::Cold) ? DeviceTier::CapacityHdd
                                                             : DeviceTier::NvmeFast;
    }

    if (erebus::has_flag((*pol)->mask, PolicyFieldMask::Profile)) {
      if ((*pol)->profile == WorkloadProfile::LowLatencyOltp) {
        return DeviceTier::NvmeFast;
      }

      if ((*pol)->profile == WorkloadProfile::SequentialBulk ||
          (*pol)->profile == WorkloadProfile::ArchiveImmutable) {
        return DeviceTier::CapacityHdd;
      }
    }

    return std::nullopt;
  }

  AllocStream hint = AllocStream::Warm;
  if (!m_inode_stream_hint.get(ino, hint)) {
    return std::nullopt;
  }

  if (hint == AllocStream::Hot) {
    return DeviceTier::NvmeFast;
  }

  if (hint == AllocStream::Cold) {
    return DeviceTier::CapacityHdd;
  }

  return std::nullopt;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<TierMigrateStats> Volume<Dev, Cache, Rt>::migrate_tiers(
    const TierMigrateOptions& opts) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  TierMigrateStats stats{};
  if (opts.max_extents == 0 || opts.max_blocks == 0 || m_devices.size() < 2) {
    return stats;
  }

  bool has_online_cold = false;
  m_devices.range(1, std::numeric_limits<std::uint16_t>::max(),
                  [&](const std::uint16_t&, const DeviceDescriptor& d) noexcept {
                    if (d.tier == DeviceTier::CapacityHdd && d.state == DeviceState::Online) {
                      has_online_cold = true;
                      return false;
                    }

                    return true;
                  });
  if (!has_online_cold) {
    return stats;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t next_gen = m_sb.generation + 1;
  RmapKey max_key{
      .physical_lba = std::numeric_limits<std::uint64_t>::max(),
      .object_id = std::numeric_limits<std::uint64_t>::max(),
      .logical_offset = std::numeric_limits<std::uint64_t>::max(),
      .disambiguator = std::numeric_limits<std::uint16_t>::max(),
      .device_id = std::numeric_limits<std::uint16_t>::max(),
  };

  while (stats.extents_scanned < opts.max_extents && stats.blocks_migrated < opts.max_blocks) {
    std::optional<RmapKey> cur{};
    std::uint32_t phys_blocks = 0;
    m_rmap.range(m_tier_cursor_key, max_key,
                 [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
                   cur = rk;
                   phys_blocks = blks;
                   return false;
                 });
    if (!cur) {
      m_tier_cursor_key = RmapKey{};
      break;
    }

    advance_tier_cursor(*cur);
    ++stats.extents_scanned;
    std::uint16_t cur_dev = cur->device_id;
    std::uint64_t old_lba = cur->physical_lba;
    Key first_key = extent_key(cur->object_id, cur->logical_offset, cur->disambiguator);
    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> first_buf{};
    auto first_rec = get_main_record(first_key, first_buf);
    auto first_de = first_rec ? decode_extent_payload(std::span{first_buf}.first(first_rec->second))
                              : std::nullopt;
    if (!first_rec || !first_de || first_de->ext.device_id != cur_dev ||
        first_de->ext.physical_lba != old_lba) {
      continue;
    }

    auto desired_tier = resolve_desired_tier(cur->object_id);
    if (!desired_tier ||
        (*desired_tier != DeviceTier::NvmeFast && *desired_tier != DeviceTier::CapacityHdd)) {
      continue;
    }

    std::uint16_t target_dev = select_device_for_tier(*desired_tier);
    if (target_dev == cur_dev || extent_uses_device(*first_de, target_dev) || phys_blocks == 0 ||
        phys_blocks > MAX_STORED_EXTENT_BLOCKS) {
      continue;
    }

    if (stats.blocks_migrated > 0 && stats.blocks_migrated + phys_blocks > opts.max_blocks) {
      break;
    }

    AlignedPage<Cache> raw_buf{m_cache, static_cast<std::size_t>(phys_blocks) * BLOCK_SIZE};
    if (!raw_buf.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (auto rr = read_stripe_blocks(cur_dev, old_lba, phys_blocks, raw_buf.span()); !rr) {
      return std::unexpected(rr.error());
    }

    if (!erebus::has_flag(first_rec->first.val_flags, ValFlags::Encrypted) &&
        ulib::crypto::Blake3::hash<16>(raw_buf.span().first(first_de->ext.physical_len)) !=
            first_de->ext.checksum) {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    AllocStream target_stream =
        (*desired_tier == DeviceTier::NvmeFast) ? AllocStream::Hot : AllocStream::Cold;
    auto new_lba = alloc_blocks_on(target_dev, phys_blocks, AllocClass::Reclaim, target_stream);
    if (!new_lba) {
      continue;
    }

    if (auto w = write_blocks_on(target_dev, *new_lba, phys_blocks, raw_buf.span(), false,
                                 target_stream);
        !w) {
      return std::unexpected(w.error());
    }

    bool any_snap_pinned = false;
    if (auto r = repoint_rmap_owners(cur_dev, old_lba, target_dev, *new_lba, next_gen,
                                     *desired_tier, nullptr, any_snap_pinned);
        !r) {
      return std::unexpected(r.error());
    }

    if (auto r = transfer_refcount_entry(cur_dev, old_lba, target_dev, *new_lba); !r) {
      return std::unexpected(r.error());
    }

    if (!any_snap_pinned) {
      if (auto fr = free_blocks_on(cur_dev, old_lba, phys_blocks, 0, /*check_refcount=*/false);
          !fr) {
        return std::unexpected(fr.error());
      }
    }

    if (*desired_tier == DeviceTier::NvmeFast) {
      ++stats.extents_promoted;
    } else {
      ++stats.extents_demoted;
    }

    stats.blocks_migrated += phys_blocks;
  }

  if (stats.blocks_migrated > 0 && opts.checkpoint) {
    if (auto r = checkpoint_epoch_locked(next_gen); !r) {
      return std::unexpected(r.error());
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return stats;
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

        RmapKey lo{.physical_lba = 0, .device_id = 0};
        RmapKey hi{
            .physical_lba = std::numeric_limits<std::uint64_t>::max(),
            .object_id = std::numeric_limits<std::uint64_t>::max(),
            .logical_offset = std::numeric_limits<std::uint64_t>::max(),
            .disambiguator = std::numeric_limits<std::uint16_t>::max(),
            .device_id = std::numeric_limits<std::uint16_t>::max(),
        };
        m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& blks) noexcept {
          chunk[fill++] = RmapDiskEntry{
              .physical_lba = rk.physical_lba,
              .object_id = rk.object_id,
              .logical_offset = rk.logical_offset,
              .block_count = blks,
              .disambiguator = rk.disambiguator,
              .device_id = rk.device_id,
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
  auto r = m_tree.scan_range(m_sb.rmap_root, lo, hi,
                             [&](const Key&, std::span<const std::byte> raw) noexcept {
                               if (raw.empty() || (raw.size() % sizeof(RmapDiskEntry)) != 0) {
                                 load_err = FsError::CorruptNode;
                                 return false;
                               }

                               std::size_t n = raw.size() / sizeof(RmapDiskEntry);
                               for (std::size_t i = 0; i < n; ++i) {
                                 RmapDiskEntry e{};
                                 std::memcpy(&e, raw.data() + i * sizeof(RmapDiskEntry), sizeof(e));
                                 RmapKey rk{
                                     .physical_lba = e.physical_lba,
                                     .object_id = e.object_id,
                                     .logical_offset = e.logical_offset,
                                     .disambiguator = e.disambiguator,
                                     .device_id = e.device_id,
                                 };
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

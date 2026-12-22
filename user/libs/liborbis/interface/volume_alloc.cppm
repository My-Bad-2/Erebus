export module erebus.orbis:volume_alloc;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::uint16_t Volume<Dev, Cache, Rt>::fdp_ruh_for_stream(AllocStream stream) const noexcept {
  std::size_t idx = static_cast<std::size_t>(stream);
  return idx < ALLOC_STREAM_COUNT ? m_fdp_ruhs[idx] : static_cast<std::uint16_t>(idx);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::write_blocks(std::uint64_t block_lba,
                                                  std::uint32_t block_count,
                                                  std::span<const std::byte> in, bool fua,
                                                  AllocStream stream) noexcept {
  auto spb = sectors_per_block();
  if (!spb) [[unlikely]] {
    return std::unexpected(spb.error());
  }

  auto end_blk = ulib::maths::checked_add(block_lba, std::uint64_t{block_count});
  auto byte_len = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
  auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
  auto sector_count = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{*spb});
  if (!end_blk || *end_blk > m_total_blocks || !byte_len || *byte_len > in.size() || !sector_lba ||
      !sector_count || *sector_count > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(FsError::OutOfBounds);
  }

  if constexpr (FdpBlockTransport<Dev>) {
    if (m_dev.fdp_enabled()) {
      std::uint16_t ruh = fdp_ruh_for_stream(stream);
      auto r = m_dev.write_sectors_hinted(*sector_lba, static_cast<std::uint32_t>(*sector_count),
                                          in.first(static_cast<std::size_t>(*byte_len)), fua, ruh);
      if (!r) {
        return r;
      }

      m_block_cache.invalidate(block_lba, block_count);
      return {};
    }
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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::reset_segment_zone_best_effort(std::uint64_t seg_idx) noexcept {
  if constexpr (ZnsBlockTransport<Dev>) {
    if (m_active_snap_count > 0) {
      return;
    }

    std::uint64_t zsecs = m_dev.zns_zone_sectors();
    auto spb = sectors_per_block();
    if (zsecs == 0 || !spb || (zsecs % *spb) != 0) {
      return;
    }

    std::uint64_t zone_blocks = zsecs / *spb;
    if (zone_blocks == 0) {
      return;
    }

    std::uint64_t seg_blks = effective_segment_blocks();
    std::uint64_t seg_start_blk = seg_idx * seg_blks;
    std::uint64_t zone_start_blk = (seg_start_blk / zone_blocks) * zone_blocks;
    auto zone_end_blk = ulib::maths::checked_add(zone_start_blk, zone_blocks);
    auto zone_lba = ulib::maths::checked_mul(zone_start_blk, std::uint64_t{*spb});
    if (!zone_end_blk || !zone_lba) {
      return;
    }

    // Never reset a zone overlapping superblock slots or the WAL ring.
    for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
      if (slot_lba >= zone_start_blk && slot_lba < *zone_end_blk) {
        return;
      }
    }

    std::uint64_t wal_start = m_sb.wal_ring_start_lba;
    std::uint64_t wal_end = wal_start + m_sb.wal_ring_blocks;
    if (zone_start_blk < wal_end && *zone_end_blk > wal_start) {
      return;
    }

    // Check live data extents across the full hardware zone.
    std::uint64_t scan_lo = zone_start_blk >= MAX_STORED_EXTENT_BLOCKS
                                ? (zone_start_blk - MAX_STORED_EXTENT_BLOCKS + 1)
                                : 0;
    RmapKey lo{.physical_lba = scan_lo};
    RmapKey hi{
        .physical_lba = *zone_end_blk > 0 ? (*zone_end_blk - 1) : 0,
        .object_id = std::numeric_limits<std::uint64_t>::max(),
        .logical_offset = std::numeric_limits<std::uint64_t>::max(),
        .disambiguator = std::numeric_limits<std::uint16_t>::max(),
    };
    bool has_live_data = false;
    m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t& phys_blks) noexcept {
      if (rk.physical_lba + phys_blks > zone_start_blk && rk.physical_lba < *zone_end_blk) {
        has_live_data = true;
        return false;
      }

      return true;
    });
    if (has_live_data || range_has_live_metadata(zone_start_blk, *zone_end_blk)) {
      return;
    }

    m_block_cache.invalidate(zone_start_blk, zone_blocks);
    (void)m_dev.zone_reset(*zone_lba);
  } else {
    (void)seg_idx;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::reset_alloc_groups() noexcept {
  m_stream_heads = {};
  m_small_slabs = {};
  m_slab_use_seq = 0;
  m_alloc_stats = {};
  m_effective_segment_blocks = compute_effective_segment_blocks();
  m_alloc_stats.effective_segment_blocks = m_effective_segment_blocks;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::uint64_t Volume<Dev, Cache, Rt>::compute_effective_segment_blocks() const noexcept {
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
  if (slots[2] <= data_start) {
    return SMALL_FILE_SLAB_BLOCKS;
  }

  std::uint64_t usable = slots[2] - data_start - (slots[1] >= data_start ? 1 : 0);
  if (m_sb.segment_sectors >= SMALL_FILE_SLAB_BLOCKS &&
      usable >= m_sb.segment_sectors * ALLOC_STREAM_COUNT) {
    return m_sb.segment_sectors;
  }

  std::uint64_t scaled = (usable / 12) & ~std::uint64_t{SMALL_FILE_SLAB_BLOCKS - 1};
  return std::max<std::uint64_t>(SMALL_FILE_SLAB_BLOCKS, scaled);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::is_owned_by_other_stream(std::size_t self_idx,
                                                      std::uint64_t lba) const noexcept {
  for (std::size_t i = 0; i < ALLOC_STREAM_COUNT; ++i) {
    if (i == self_idx || !m_stream_heads[i].active) {
      continue;
    }

    if (lba >= m_stream_heads[i].seg_start && lba < m_stream_heads[i].seg_end) {
      return true;
    }
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<typename Volume<Dev, Cache, Rt>::StreamHead>>
Volume<Dev, Cache, Rt>::claim_clean_segment(std::uint64_t min_blocks) noexcept {
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t seg_blks = effective_segment_blocks();
  std::uint64_t want = std::max(seg_blks, min_blocks);

  std::uint64_t seg_start = m_sb.next_alloc_lba;
  if (seg_start == slots[1]) {
    seg_start = slots[1] + 1;
    m_sb.next_alloc_lba = seg_start;
  }

  if (seg_start >= slots[2]) {
    return std::optional<StreamHead>{};
  }

  std::uint64_t seg_end = (slots[2] - seg_start > want) ? (seg_start + want) : slots[2];

  if (seg_start < slots[1] && seg_end > slots[1]) {
    if (slots[1] - seg_start >= min_blocks) {
      seg_end = slots[1];
    } else {
      // Park the small pre-midpoint sliver in m_reusable_frees so zero blocks are lost.
      if (auto r = m_reusable_frees.insert(seg_start, slots[1] - seg_start); !r) {
        return std::unexpected(r.error());
      }

      m_sb.next_alloc_lba = slots[1] + 1;
      seg_start = slots[1] + 1;
      if (seg_start >= slots[2]) {
        return std::optional<StreamHead>{};
      }

      seg_end = (slots[2] - seg_start > want) ? (seg_start + want) : slots[2];
    }
  }

  std::uint64_t len = seg_end - seg_start;
  if (len == 0) {
    return std::optional<StreamHead>{};
  }

  if (auto r = m_reusable_frees.insert(seg_start, len); !r) {
    return std::unexpected(r.error());
  }

  m_sb.next_alloc_lba = seg_end;
  if (len < min_blocks) {
    return std::optional<StreamHead>{};
  }

  return StreamHead{
      .seg_id = seg_start / seg_blks,
      .seg_start = seg_start,
      .seg_end = seg_end,
      .cursor = seg_start,
      .active = true,
  };
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::open_stream_segment(AllocStream stream,
                                                         std::uint64_t min_blocks) noexcept {
  std::size_t idx = static_cast<std::size_t>(stream);
  auto clean = claim_clean_segment(min_blocks);
  if (!clean) {
    return std::unexpected(clean.error());
  }

  if (*clean) {
    m_stream_heads[idx] = **clean;
    m_alloc_stats.stream_active[idx] = true;
    m_alloc_stats.stream_active_seg[idx] = m_stream_heads[idx].seg_id;
    return true;
  }

  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
  std::uint64_t seg_blks = effective_segment_blocks();

  std::optional<StreamHead> recycled{};
  m_reusable_frees.for_each([&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
    if (v < min_blocks || is_owned_by_other_stream(idx, k)) {
      return true;
    }

    std::uint64_t seg_id = k / seg_blks;
    std::uint64_t s_start = std::max(data_start, seg_id * seg_blks);
    std::uint64_t s_end = std::min(slots[2], (seg_id + 1) * seg_blks);
    if (k < slots[1] && s_end > slots[1]) {
      s_end = slots[1];
    } else if (k > slots[1] && s_start <= slots[1]) {
      s_start = slots[1] + 1;
    }

    std::uint64_t clipped_end = std::min(k + v, s_end);
    if (clipped_end > k && (clipped_end - k) >= min_blocks) {
      recycled = StreamHead{
          .seg_id = seg_id,
          .seg_start = s_start,
          .seg_end = s_end,
          .cursor = k,
          .active = true,
      };
      return false;
    }

    return true;
  });

  if (!recycled) {
    return false;
  }

  m_stream_heads[idx] = *recycled;
  m_alloc_stats.stream_active[idx] = true;
  m_alloc_stats.stream_active_seg[idx] = m_stream_heads[idx].seg_id;
  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<std::uint64_t>> Volume<Dev, Cache, Rt>::reserve_slab_window(
    AllocStream stream, std::uint64_t window_blocks) noexcept {
  std::size_t idx = static_cast<std::size_t>(stream);
  StreamHead& head = m_stream_heads[idx];

  if (head.active) {
    if (auto lba = m_reusable_frees.find_in_range(head.cursor, head.seg_end, window_blocks)) {
      head.cursor = *lba + window_blocks;
      return lba;
    }
  }

  auto opened = open_stream_segment(stream, window_blocks);
  if (!opened) {
    return std::unexpected(opened.error());
  }

  if (*opened) {
    if (auto lba = m_reusable_frees.find_in_range(head.cursor, head.seg_end, window_blocks)) {
      head.cursor = *lba + window_blocks;
      return lba;
    }
  }

  return std::optional<std::uint64_t>{};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::has_alloc_exclusion() const noexcept {
  return (m_alloc_exclude_lo < m_alloc_exclude_hi) || (m_alloc_exclude_single != 0);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::optional<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_in_non_excluded_range(
    std::uint64_t lo, std::uint64_t hi, std::uint64_t count) noexcept {
  if (lo >= hi || (hi - lo) < count) {
    return std::nullopt;
  }

  if (m_alloc_exclude_single != 0 && m_alloc_exclude_single >= lo && m_alloc_exclude_single < hi) {
    if (auto a = m_reusable_frees.alloc_in_range(lo, m_alloc_exclude_single, count)) {
      return a;
    }

    return m_reusable_frees.alloc_in_range(m_alloc_exclude_single + 1, hi, count);
  }

  return m_reusable_frees.alloc_in_range(lo, hi, count);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_blocks_excluding(std::uint64_t count,
                                                                     AllocStream stream) noexcept {
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t excl_lo = m_alloc_exclude_lo;
  std::uint64_t excl_hi = m_alloc_exclude_hi;
  std::size_t idx = static_cast<std::size_t>(stream);

  auto try_reusable = [&]() noexcept -> std::optional<std::uint64_t> {
    if (excl_lo < excl_hi) {
      if (auto a = alloc_in_non_excluded_range(0, excl_lo, count)) {
        return a;
      }

      if (excl_hi < slots[2]) {
        return alloc_in_non_excluded_range(excl_hi, slots[2], count);
      }

      return std::nullopt;
    }

    return alloc_in_non_excluded_range(0, slots[2], count);
  };

  if (auto lba = try_reusable()) {
    if (m_tx_depth > 0) {
      (void)m_tx_allocs.insert(*lba, count);
    }

    m_alloc_stats.stream_alloc_blocks[idx] += count;
    return *lba;
  }

  // Pull virgin space into m_reusable_frees if any remains, then retry outside the exclusion.
  while (m_sb.next_alloc_lba < slots[2]) {
    auto virgin = claim_clean_segment(count);
    if (!virgin) {
      return std::unexpected(virgin.error());
    }

    if (auto lba = try_reusable()) {
      if (m_tx_depth > 0) {
        (void)m_tx_allocs.insert(*lba, count);
      }

      m_alloc_stats.stream_alloc_blocks[idx] += count;
      return *lba;
    }

    if (!*virgin) {
      break;
    }
  }

  return std::unexpected(FsError::NoSpace);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_blocks(std::uint64_t count, AllocClass cls,
                                                           AllocStream stream) noexcept {
  if (count == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (cls == AllocClass::User) {
    std::uint64_t avail = available_alloc_blocks();
    if (avail < count || (avail - count) < m_reserved_blocks) {
      return std::unexpected(FsError::NoSpace);
    }
  }

  if (has_alloc_exclusion()) {
    return alloc_blocks_excluding(count, stream);
  }

  std::size_t idx = static_cast<std::size_t>(stream);
  StreamHead& head = m_stream_heads[idx];

  // Append within this stream's active write-head segment.
  if (head.active) {
    if (auto lba = m_reusable_frees.alloc_in_range(head.cursor, head.seg_end, count)) {
      head.cursor = *lba + count;
      if (m_tx_depth > 0) {
        (void)m_tx_allocs.insert(*lba, count);
      }

      m_alloc_stats.stream_alloc_blocks[idx] += count;
      return *lba;
    }
  }

  // Open a fresh segment for this stream.
  auto opened = open_stream_segment(stream, count);
  if (!opened) {
    return std::unexpected(opened.error());
  }

  if (*opened) {
    if (auto lba = m_reusable_frees.alloc_in_range(head.cursor, head.seg_end, count)) {
      head.cursor = *lba + count;
      if (m_tx_depth > 0) {
        (void)m_tx_allocs.insert(*lba, count);
      }

      m_alloc_stats.stream_alloc_blocks[idx] += count;
      return *lba;
    }
  }

  // Fallback under heavy fragmentation / near-ENOSPC so valid free space is never wasted.
  if (auto reused = m_reusable_frees.alloc_first_fit(count)) {
    if (m_tx_depth > 0) {
      (void)m_tx_allocs.insert(*reused, count);
    }

    ++m_alloc_stats.fallback_allocs;
    m_alloc_stats.stream_alloc_blocks[idx] += count;
    return *reused;
  }

  return std::unexpected(FsError::NoSpace);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_small_file_blocks(std::uint64_t ino,
                                                                      std::uint32_t count,
                                                                      AllocClass cls) noexcept {
  if (has_alloc_exclusion() || cls != AllocClass::User || count == 0 ||
      count > SMALL_FILE_MAX_BLOCKS) {
    return alloc_blocks(count, cls, AllocStream::Hot);
  }

  std::uint64_t avail = available_alloc_blocks();
  if (avail < count || (avail - count) < m_reserved_blocks) {
    return std::unexpected(FsError::NoSpace);
  }

  std::uint64_t group_id = 0;
  (void)m_inode_parent_hint.get(ino, group_id);

  // Try existing active slab for this directory group.
  for (SmallFileSlab& slab : m_small_slabs) {
    if (!slab.active || slab.group_id != group_id) {
      continue;
    }

    if (slab.used_blocks + count <= slab.total_blocks) {
      std::uint64_t cand = slab.base_lba + slab.used_blocks;
      if (m_reusable_frees.contains(cand, count)) {
        if (auto r = m_reusable_frees.carve(cand, count); !r) {
          return std::unexpected(r.error());
        }

        slab.used_blocks += count;
        slab.last_use_seq = ++m_slab_use_seq;
        if (slab.used_blocks >= slab.total_blocks) {
          slab.active = false;
        }

        if (m_tx_depth > 0) {
          (void)m_tx_allocs.insert(cand, count);
        }

        ++m_alloc_stats.slab_hits;
        m_alloc_stats.stream_alloc_blocks[static_cast<std::size_t>(AllocStream::Hot)] += count;
        return cand;
      }
    }

    // Slab is full or was reclaimed by space-pressure fallback; retire and open a fresh one.
    slab.active = false;
  }

  // Reserve a fresh 64 KiB (16-block) contiguous window in the Hot stream.
  auto win = reserve_slab_window(AllocStream::Hot, SMALL_FILE_SLAB_BLOCKS);
  if (!win) {
    return std::unexpected(win.error());
  }

  if (*win && m_reusable_frees.contains(**win, count)) {
    if (auto r = m_reusable_frees.carve(**win, count); !r) {
      return std::unexpected(r.error());
    }

    SmallFileSlab* target = nullptr;
    for (SmallFileSlab& s : m_small_slabs) {
      if (!s.active) {
        target = &s;
        break;
      }
    }

    if (target == nullptr) {
      target = &m_small_slabs[0];
      for (std::size_t i = 1; i < SMALL_FILE_SLAB_CACHE_SIZE; ++i) {
        if (m_small_slabs[i].last_use_seq < target->last_use_seq) {
          target = &m_small_slabs[i];
        }
      }

      ++m_alloc_stats.slab_evictions;
    }

    *target = SmallFileSlab{
        .group_id = group_id,
        .base_lba = **win,
        .used_blocks = count,
        .total_blocks = SMALL_FILE_SLAB_BLOCKS,
        .last_use_seq = ++m_slab_use_seq,
        .active = (count < SMALL_FILE_SLAB_BLOCKS),
    };

    if (m_tx_depth > 0) {
      (void)m_tx_allocs.insert(**win, count);
    }

    ++m_alloc_stats.slab_opens;
    m_alloc_stats.stream_alloc_blocks[static_cast<std::size_t>(AllocStream::Hot)] += count;
    return **win;
  }

  return alloc_blocks(count, cls, AllocStream::Hot);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
AllocStream Volume<Dev, Cache, Rt>::classify_write_stream(
    std::uint64_t ino, std::uint64_t logical_offset, std::uint32_t logical_blocks,
    bool is_compaction, const std::optional<StoragePolicyVal>& pol) const noexcept {
  if (pol) {
    if (erebus::has_flag(pol->mask, PolicyFieldMask::Stream)) {
      return pol->preferred_stream;
    }

    if (erebus::has_flag(pol->mask, PolicyFieldMask::Profile)) {
      if (pol->profile == WorkloadProfile::LowLatencyOltp) {
        return AllocStream::Hot;
      }

      if (pol->profile == WorkloadProfile::SequentialBulk ||
          pol->profile == WorkloadProfile::ArchiveImmutable) {
        return AllocStream::Cold;
      }
    }
  }

  AllocStream hinted = AllocStream::Warm;
  if (m_inode_stream_hint.get(ino, hinted) &&
      static_cast<std::size_t>(hinted) < ALLOC_STREAM_COUNT) {
    return hinted;
  }

  if (is_compaction ||
      (logical_blocks == MAX_EXTENT_BLOCKS && logical_offset >= MAX_EXTENT_BYTES)) {
    return AllocStream::Cold;
  }

  if (logical_offset == 0 && logical_blocks <= SMALL_FILE_MAX_BLOCKS) {
    return AllocStream::Hot;
  }

  return AllocStream::Warm;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::pair<std::uint64_t, std::uint32_t>> Volume<Dev, Cache, Rt>::validate_device_io(
    std::uint16_t device_id, std::uint64_t block_lba, std::uint32_t block_count,
    std::size_t buf_size) const noexcept {
  if constexpr (MultiDeviceTransport<Dev>) {
    std::uint32_t sec_sz = m_dev.device_sector_size(device_id);
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::uint32_t spb = BLOCK_SIZE / sec_sz;
    auto byte_len = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
    auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{spb});
    auto sector_count = ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{spb});
    auto sector_end = (sector_lba && sector_count)
                          ? ulib::maths::checked_add(*sector_lba, *sector_count)
                          : std::nullopt;
    if (!byte_len || *byte_len > buf_size || !sector_end ||
        *sector_end > m_dev.device_total_sectors(device_id) ||
        *sector_count > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return std::pair{*sector_lba, static_cast<std::uint32_t>(*sector_count)};
  } else {
    (void)device_id;
    (void)block_lba;
    (void)block_count;
    (void)buf_size;
    return std::unexpected(FsError::Unsupported);
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_blocks_on(std::uint16_t device_id,
                                                    std::uint64_t block_lba,
                                                    std::uint32_t block_count,
                                                    std::span<std::byte> out) noexcept {
  if constexpr (MultiDeviceTransport<Dev>) {
    if (device_id != 0) {
      auto geom = validate_device_io(device_id, block_lba, block_count, out.size());
      if (!geom) [[unlikely]] {
        return std::unexpected(geom.error());
      }

      std::size_t byte_len = static_cast<std::size_t>(block_count) * BLOCK_SIZE;
      return m_dev.read_device_sectors(device_id, geom->first, geom->second, out.first(byte_len));
    }
  } else {
    (void)device_id;
  }

  return read_blocks(block_lba, block_count, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::write_blocks_on(std::uint16_t device_id,
                                                     std::uint64_t block_lba,
                                                     std::uint32_t block_count,
                                                     std::span<const std::byte> in, bool fua,
                                                     AllocStream stream) noexcept {
  if constexpr (MultiDeviceTransport<Dev>) {
    if (device_id != 0) {
      auto geom = validate_device_io(device_id, block_lba, block_count, in.size());
      if (!geom) [[unlikely]] {
        return std::unexpected(geom.error());
      }

      std::size_t byte_len = static_cast<std::size_t>(block_count) * BLOCK_SIZE;
      return m_dev.write_device_sectors(device_id, geom->first, geom->second, in.first(byte_len),
                                        fua);
    }
  } else {
    (void)device_id;
  }

  return write_blocks(block_lba, block_count, in, fua, stream);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::flush_all_devices() noexcept {
  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  if constexpr (MultiDeviceTransport<Dev>) {
    Result<void> err{};
    m_devices.range(1, std::numeric_limits<std::uint16_t>::max(),
                    [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                      if (desc.state != DeviceState::Offline) {
                        if (auto r = m_dev.flush_device(id); !r) {
                          err = r;
                          return false;
                        }
                      }

                      return true;
                    });
    return err;
  }

  return {};
}
}  // namespace orbis

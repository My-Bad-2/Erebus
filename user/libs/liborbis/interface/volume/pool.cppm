export module erebus.orbis:volume_pool;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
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

}  // namespace orbis

export module erebus.orbis:volume_alloc_pool;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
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
    if (device_id == 0) {
      return write_blocks(block_lba, block_count, in, fua, stream);
    }

    auto geom = validate_device_io(device_id, block_lba, block_count, in.size());
    if (!geom) [[unlikely]] {
      return std::unexpected(geom.error());
    }

    std::size_t byte_len = static_cast<std::size_t>(block_count) * BLOCK_SIZE;
    if constexpr (requires(Dev& d, const Dev& cd) {
                    { cd.fdp_enabled(device_id) } noexcept -> std::same_as<bool>;
                    {
                      d.write_device_sectors_hinted(device_id, geom->first, geom->second,
                                                    in.first(byte_len), fua, std::uint16_t{})
                    } noexcept -> std::same_as<Result<void>>;
                  }) {
      if (m_dev.fdp_enabled(device_id)) {
        std::uint16_t ruh = fdp_ruh_for_device(device_id, stream);
        return m_dev.write_device_sectors_hinted(device_id, geom->first, geom->second,
                                                 in.first(byte_len), fua, ruh);
      }
    }

    return m_dev.write_device_sectors(device_id, geom->first, geom->second, in.first(byte_len),
                                      fua);
  } else {
    (void)device_id;
    return write_blocks(block_lba, block_count, in, fua, stream);
  }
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
                        if (m_in_mount_recovery && m_dev.device_sector_size(id) == 0) {
                          return true;
                        }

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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<typename Volume<Dev, Cache, Rt>::SecondaryAllocSlot*>
Volume<Dev, Cache, Rt>::get_or_create_sec_alloc(std::uint16_t device_id) noexcept {
  if (device_id == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  SecondaryAllocSlot* existing = nullptr;
  if (m_sec_allocs.get(device_id, existing) && existing != nullptr) {
    return existing;
  }

  std::byte* raw = m_cache.alloc_aligned(sizeof(SecondaryAllocSlot));
  if (raw == nullptr) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto* slot = new (raw) SecondaryAllocSlot{device_id, m_cache};
  if (!m_sec_allocs.insert(device_id, slot)) [[unlikely]] {
    slot->~SecondaryAllocSlot();
    m_cache.free_aligned(raw, sizeof(SecondaryAllocSlot));
    return std::unexpected(FsError::OutOfMemory);
  }

  return slot;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::clear_sec_allocs() noexcept {
  m_sec_allocs.range(0, std::numeric_limits<std::uint16_t>::max(),
                     [this](const std::uint16_t&, SecondaryAllocSlot* slot) noexcept {
                       if (slot != nullptr) {
                         slot->~SecondaryAllocSlot();
                         m_cache.free_aligned(reinterpret_cast<std::byte*>(slot),
                                              sizeof(SecondaryAllocSlot));
                       }
                       return true;
                     });
  m_sec_allocs.clear();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_secondary_excluding(
    SecondaryAllocSlot* slot, std::uint64_t total_blocks, std::uint64_t count) noexcept {
  if (auto reused = slot->reusable_frees.alloc_in_range(1, m_alloc_exclude_lo, count)) {
    return *reused;
  }

  if (auto reused2 = slot->reusable_frees.alloc_in_range(m_alloc_exclude_hi, total_blocks, count)) {
    return *reused2;
  }

  std::uint64_t cand = slot->next_alloc_lba;
  auto cand_end = ulib::maths::checked_add(cand, count);
  if (cand_end && cand < m_alloc_exclude_hi && *cand_end > m_alloc_exclude_lo) {
    if (m_alloc_exclude_hi > cand) {
      if (auto r = slot->reusable_frees.insert(cand, m_alloc_exclude_hi - cand); !r) {
        return std::unexpected(r.error());
      }
    }

    cand = m_alloc_exclude_hi;
    cand_end = ulib::maths::checked_add(cand, count);
  }

  if (!cand_end || *cand_end > total_blocks) {
    return std::unexpected(FsError::NoSpace);
  }

  slot->next_alloc_lba = *cand_end;
  return cand;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::alloc_blocks_on(std::uint16_t device_id,
                                                              std::uint64_t count, AllocClass cls,
                                                              AllocStream stream) noexcept {
  if (device_id == 0) {
    return alloc_blocks(count, cls, stream);
  }

  if (count == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  DeviceDescriptor desc{};
  if (!m_devices.get(device_id, desc) || desc.state != DeviceState::Online) [[unlikely]] {
    return std::unexpected(FsError::NotFound);
  }

  auto slot_res = get_or_create_sec_alloc(device_id);
  if (!slot_res) {
    return std::unexpected(slot_res.error());
  }

  SecondaryAllocSlot* slot = *slot_res;
  std::uint64_t lba = 0;
  bool has_excl = (m_alloc_exclude_dev == device_id) && (m_alloc_exclude_lo < m_alloc_exclude_hi);
  if (has_excl) {
    auto res = alloc_secondary_excluding(slot, desc.total_blocks, count);
    if (!res) {
      return std::unexpected(res.error());
    }

    lba = *res;
  } else if (auto reused = slot->reusable_frees.alloc_first_fit(count)) {
    lba = *reused;
  } else {
    auto end = ulib::maths::checked_add(slot->next_alloc_lba, count);
    if (!end || *end > desc.total_blocks) {
      return std::unexpected(FsError::NoSpace);
    }

    lba = slot->next_alloc_lba;
    slot->next_alloc_lba = *end;
  }

  desc.allocated_blocks += count;
  if (!m_devices.insert(device_id, desc)) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  m_devices_dirty = true;
  return lba;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::free_blocks_on(std::uint16_t device_id,
                                                    std::uint64_t physical_lba,
                                                    std::uint64_t block_count,
                                                    std::uint64_t ext_gen,
                                                    bool check_refcount) noexcept {
  if (device_id == 0) {
    return free_extent_blocks(0, physical_lba, block_count, ext_gen, check_refcount);
  }

  if (physical_lba == 0 || block_count == 0) {
    return {};
  }

  if (check_refcount) {
    RefcountKey rk{.device_id = device_id, .physical_lba = physical_lba};
    RefcountVal cur{};
    if (m_refcounts.get(rk, cur) && cur.refcount > 1) {
      --cur.refcount;
      if (cur.refcount <= 1) {
        (void)m_refcounts.erase(rk);
      } else if (!m_refcounts.insert(rk, cur)) {
        return std::unexpected(FsError::OutOfMemory);
      }

      if (!m_dirty_refcounts.insert(rk, 1)) {
        return std::unexpected(FsError::OutOfMemory);
      }

      m_refcounts_dirty = true;
      return {};
    }
  }

  if (m_active_snap_count > 0 && ext_gen < m_max_snap_extent_gen) {
    return {};
  }

  auto slot_res = get_or_create_sec_alloc(device_id);
  if (!slot_res) {
    return std::unexpected(slot_res.error());
  }

  // Quarantine until checkpoint_epoch_locked() commits SB G+1.
  if (auto r = (*slot_res)->deferred_frees.insert(physical_lba, block_count); !r) {
    return r;
  }

  DeviceDescriptor desc{};
  if (m_devices.get(device_id, desc)) {
    desc.allocated_blocks =
        (desc.allocated_blocks >= block_count) ? (desc.allocated_blocks - block_count) : 0;
    if (!m_devices.insert(device_id, desc)) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    m_devices_dirty = true;
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rebuild_secondary_allocators() noexcept {
  clear_sec_allocs();

  FsError init_err = FsError::Ok;
  m_devices.range(1, std::numeric_limits<std::uint16_t>::max(),
                  [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                    auto slot_res = get_or_create_sec_alloc(id);
                    if (!slot_res) {
                      init_err = slot_res.error();
                      return false;
                    }

                    SecondaryAllocSlot* slot = *slot_res;
                    if (desc.total_blocks > 1) {
                      if (auto r = slot->reusable_frees.insert(1, desc.total_blocks - 1); !r) {
                        init_err = r.error();
                        return false;
                      }

                      slot->next_alloc_lba = desc.total_blocks;
                    } else {
                      slot->next_alloc_lba = 1;
                    }

                    return true;
                  });
  if (init_err != FsError::Ok) {
    return std::unexpected(init_err);
  }

  if (m_sec_allocs.empty()) {
    return {};
  }

  auto carve_tree = [&](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    auto carve_mirrors =
        m_tree.for_each_node(root, [&](const TreePtr& ptr) noexcept -> Result<void> {
          if (!ptr.is_cross_dev_dup()) {
            return {};
          }

          SecondaryAllocSlot* slot = nullptr;
          if (m_sec_allocs.get(ptr.mirror_device_id, slot) && slot != nullptr) {
            return slot->reusable_frees.carve(ptr.mirror_lba, 1);
          }

          return {};
        });
    if (!carve_mirrors) {
      return carve_mirrors;
    }

    Key lo{};
    lo.object_id = FIRST_USER_INODE_ID;
    lo.record_type = RecordType::Extent;

    Key hi{};
    hi.object_id = std::numeric_limits<std::uint64_t>::max();
    hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
    hi.disambiguator = std::numeric_limits<std::uint16_t>::max();
    hi.snapshot_id = std::numeric_limits<std::uint32_t>::max();
    hi.record_type = static_cast<RecordType>(0xFF);

    FsError scan_err = FsError::Ok;
    auto r =
        m_tree.scan_range(root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          if (k.record_type != RecordType::Extent) {
            return true;
          }

          auto dec = decode_val(raw);
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
            return true;
          }

          for_each_extent_stripe(*de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                          std::uint32_t s_blks) noexcept {
            if (s_dev == 0 || s_lba == 0 || s_blks == 0 || scan_err != FsError::Ok) {
              return;
            }

            SecondaryAllocSlot* slot = nullptr;
            if (m_sec_allocs.get(s_dev, slot) && slot != nullptr) {
              if (auto c = slot->reusable_frees.carve(s_lba, s_blks); !c) {
                scan_err = c.error();
              }
            }
          });

          return scan_err == FsError::Ok;
        });
    if (!r) {
      return r;
    }

    return scan_err == FsError::Ok ? Result<void>{} : std::unexpected(scan_err);
  };

  auto carve_aux_mirrors = [&](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    return m_tree.for_each_node(root, [&](const TreePtr& ptr) noexcept -> Result<void> {
      if (!ptr.is_cross_dev_dup()) {
        return {};
      }

      SecondaryAllocSlot* slot = nullptr;
      if (m_sec_allocs.get(ptr.mirror_device_id, slot) && slot != nullptr) {
        return slot->reusable_frees.carve(ptr.mirror_lba, 1);
      }

      return {};
    });
  };

  if (auto r = carve_tree(m_sb.main_root); !r) {
    return r;
  }

  for (const TreePtr* aux :
       {&m_sb.alloc_root, &m_sb.device_table_ptr, &m_sb.rmap_root, &m_sb.snap_root}) {
    if (auto r = carve_aux_mirrors(*aux); !r) {
      return r;
    }
  }

  if (!m_sb.snap_root.empty()) {
    Key slo = snapshot_key(0);
    Key shi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    FsError snap_err = FsError::Ok;
    auto r = m_tree.scan_range(m_sb.snap_root, slo, shi,
                               [&](const Key&, std::span<const std::byte> raw) noexcept {
                                 auto dec = decode_val(raw);
                                 if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                                   snap_err = FsError::CorruptNode;
                                   return false;
                                 }

                                 SnapshotVal sv{};
                                 std::memcpy(&sv, dec->second.data(), sizeof(sv));
                                 if (auto c = carve_tree(sv.main_root); !c) {
                                   snap_err = c.error();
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

  m_sec_allocs.range(1, std::numeric_limits<std::uint16_t>::max(),
                     [&](const std::uint16_t& id, SecondaryAllocSlot* slot) noexcept {
                       DeviceDescriptor desc{};
                       if (slot != nullptr && m_devices.get(id, desc)) {
                         std::uint64_t usable = desc.total_blocks > 1 ? (desc.total_blocks - 1) : 0;
                         std::uint64_t free_blks = slot->reusable_frees.total_blocks();
                         desc.allocated_blocks = usable > free_blks ? (usable - free_blks) : 0;
                         (void)m_devices.insert(id, desc);
                       }

                       return true;
                     });

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::discard_secondary_frees(std::uint16_t id,
                                                     SecondaryAllocSlot* slot) noexcept {
  if constexpr (MultiDeviceTransport<Dev>) {
    std::uint32_t sec_sz = m_dev.device_sector_size(id);
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) {
      return;
    }

    std::uint32_t spb = BLOCK_SIZE / sec_sz;
    slot->deferred_frees.for_each(
        [&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
          auto sec_lba = ulib::maths::checked_mul(lba, std::uint64_t{spb});
          auto sec_cnt = ulib::maths::checked_mul(count, std::uint64_t{spb});
          if (sec_lba && sec_cnt && *sec_cnt <= std::numeric_limits<std::uint32_t>::max()) {
            (void)m_dev.discard_device(id, *sec_lba, static_cast<std::uint32_t>(*sec_cnt));
          }

          return true;
        });
  } else {
    (void)id;
    (void)slot;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::reset_secondary_zns_zones(std::uint16_t id,
                                                       SecondaryAllocSlot* slot) noexcept {
  if constexpr (MultiDeviceTransport<Dev> &&
                requires(Dev& d, const Dev& cd, std::uint16_t did, std::uint64_t zlba) {
                  { cd.zns_zone_sectors(did) } noexcept -> std::same_as<std::uint64_t>;
                  { d.zone_reset_device(did, zlba) } noexcept -> std::same_as<Result<void>>;
                }) {
    if (m_active_snap_count != 0) {
      return;
    }

    std::uint64_t zsecs = m_dev.zns_zone_sectors(id);
    std::uint32_t sec_sz = m_dev.device_sector_size(id);
    DeviceDescriptor desc{};
    if (zsecs == 0 || sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz) ||
        !m_devices.get(id, desc)) {
      return;
    }

    std::uint32_t spb = BLOCK_SIZE / sec_sz;
    if ((zsecs % spb) != 0) {
      return;
    }

    std::uint64_t zone_blocks = zsecs / spb;
    if (zone_blocks == 0) {
      return;
    }

    std::uint64_t last_zone = std::numeric_limits<std::uint64_t>::max();
    slot->deferred_frees.for_each([&](const std::uint64_t& lba,
                                      const std::uint64_t& count) noexcept {
      if (count == 0) {
        return true;
      }

      std::uint64_t z_lo = lba / zone_blocks;
      std::uint64_t z_hi = (lba + count - 1) / zone_blocks;
      for (std::uint64_t z = z_lo; z <= z_hi; ++z) {
        if (z == last_zone) {
          continue;
        }

        last_zone = z;
        std::uint64_t z_start = z * zone_blocks;
        auto z_end = ulib::maths::checked_add(z_start, zone_blocks);
        if (z_start == 0 || !z_end || *z_end > desc.total_blocks) {
          continue;
        }

        std::uint64_t alloc_end = std::min(*z_end, slot->next_alloc_lba);
        if (alloc_end > z_start && !slot->reusable_frees.contains(z_start, alloc_end - z_start)) {
          continue;
        }

        if (auto z_lba = ulib::maths::checked_mul(z_start, std::uint64_t{spb})) {
          (void)m_dev.zone_reset_device(id, *z_lba);
        }
      }

      return true;
    });
  } else {
    (void)id;
    (void)slot;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::optional<std::uint16_t> Volume<Dev, Cache, Rt>::select_dup_meta_mirror_device() noexcept {
  if (!m_dup_meta) {
    return std::nullopt;
  }

  if constexpr (MultiDeviceTransport<Dev>) {
    std::optional<std::uint16_t> nvme_best{};
    std::optional<std::uint16_t> any_after{};
    std::optional<std::uint16_t> any_first{};

    m_devices.range(
        1, std::numeric_limits<std::uint16_t>::max(),
        [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
          if (desc.state != DeviceState::Online || id == m_alloc_exclude_dev) {
            return true;
          }

          if (m_dev.device_sector_size(id) == 0 || m_dev.device_total_sectors(id) == 0) {
            return true;
          }

          SecondaryAllocSlot* slot = nullptr;
          bool has_space = true;
          if (m_sec_allocs.get(id, slot) && slot != nullptr) {
            has_space =
                slot->reusable_frees.total_blocks() > 0 || slot->next_alloc_lba < desc.total_blocks;
          }

          if (!has_space) {
            return true;
          }

          if (!any_first) {
            any_first = id;
          }

          if (!any_after && id > m_dup_meta_rr_cursor) {
            any_after = id;
          }

          if (desc.tier == DeviceTier::NvmeFast && !nvme_best) {
            nvme_best = id;
          }

          return true;
        });

    auto chosen = nvme_best ? nvme_best : (any_after ? any_after : any_first);
    if (chosen) {
      m_dup_meta_rr_cursor = *chosen;
    }

    return chosen;
  } else {
    return std::nullopt;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<MetaNodeAlloc> Volume<Dev, Cache, Rt>::alloc_meta_node(AllocClass cls) noexcept {
  if (!m_dup_meta) {
    auto lba = alloc_blocks(1, cls, AllocStream::Hot);
    if (!lba) {
      return std::unexpected(lba.error());
    }

    return MetaNodeAlloc{.lba = *lba};
  }

  if (auto mirror_dev = select_dup_meta_mirror_device()) {
    auto mirror_lba = alloc_blocks_on(*mirror_dev, 1, cls, AllocStream::Hot);
    if (mirror_lba) {
      auto primary_lba = alloc_blocks(1, cls, AllocStream::Hot);
      if (!primary_lba) {
        (void)free_blocks_on(*mirror_dev, *mirror_lba, 1, /*ext_gen=*/0, /*check_refcount=*/false);
        return std::unexpected(primary_lba.error());
      }

      return MetaNodeAlloc{
          .lba = *primary_lba,
          .mirror_lba = *mirror_lba,
          .mirror_device_id = *mirror_dev,
          .cross_dev = true,
          .same_dev_dup = false,
      };
    }
  }

  auto lba = alloc_blocks(2, cls, AllocStream::Hot);
  if (!lba) {
    return std::unexpected(lba.error());
  }

  return MetaNodeAlloc{.lba = *lba, .same_dev_dup = true};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::free_meta_node(const TreePtr& ptr, bool track_frees,
                                                    bool snapshot_aware) noexcept {
  if (!track_frees || ptr.empty()) {
    return {};
  }

  if (auto r = free_blocks(ptr.lba, ptr.primary_block_count(), ptr.generation,
                           /*committed_data=*/false, snapshot_aware);
      !r) {
    return r;
  }

  if (ptr.is_cross_dev_dup()) {
    bool pinned_by_snap =
        snapshot_aware && m_active_snap_count > 0 && ptr.generation <= m_max_snap_gen;
    if (!pinned_by_snap) {
      return free_blocks_on(ptr.mirror_device_id, ptr.mirror_lba, 1, /*ext_gen=*/0,
                            /*check_refcount=*/false);
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::commit_secondary_deferred_frees() noexcept {
  m_sec_allocs.range(1, std::numeric_limits<std::uint16_t>::max(),
                     [&](const std::uint16_t& id, SecondaryAllocSlot* slot) noexcept {
                       if (slot == nullptr || slot->deferred_frees.total_blocks() == 0) {
                         return true;
                       }

                       discard_secondary_frees(id, slot);
                       (void)slot->reusable_frees.merge_from(slot->deferred_frees);
                       reset_secondary_zns_zones(id, slot);
                       slot->deferred_frees.reset();
                       return true;
                     });
}

}  // namespace orbis

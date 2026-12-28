export module erebus.orbis:volume_snapshots;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::inc_extent_refcount(std::uint16_t device_id,
                                                         std::uint64_t physical_lba,
                                                         std::uint32_t block_count) noexcept {
  if (physical_lba == 0 || block_count == 0) {
    return {};
  }

  RefcountKey rk{.device_id = device_id, .physical_lba = physical_lba};
  RefcountVal cur{};
  if (m_refcounts.get(rk, cur)) {
    if (cur.refcount == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    ++cur.refcount;
  } else {
    cur.physical_lba = physical_lba;
    cur.block_count = block_count;
    cur.refcount = 2;  // 1 implicit owner + 1 new clone
  }

  if (!m_refcounts.insert(rk, cur) || !m_dirty_refcounts.insert(rk, 1)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  m_sb.incompat_flags |= static_cast<std::uint64_t>(IncompatFlags::ExtentRefcounts);
  m_refcounts_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::free_extent_blocks(std::uint16_t device_id,
                                                        std::uint64_t physical_lba,
                                                        std::uint64_t block_count,
                                                        std::uint64_t ext_gen,
                                                        bool check_refcount) noexcept {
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

  if (device_id != 0) {
    return free_blocks_on(device_id, physical_lba, block_count, ext_gen, /*check_refcount=*/false);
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

  Key rc_lo = refcount_key(0, 0);
  Key rc_hi = refcount_key(std::numeric_limits<std::uint16_t>::max(),
                           std::numeric_limits<std::uint64_t>::max());
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(m_sb.main_root, rc_lo, rc_hi,
                                 [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                   auto dec = decode_val(raw);
                                   if (!dec || dec->second.size() != sizeof(RefcountVal)) {
                                     scan_err = FsError::CorruptNode;
                                     return false;
                                   }

                                   RefcountVal rv{};
                                   std::memcpy(&rv, dec->second.data(), sizeof(rv));
                                   RefcountKey rk{.device_id = k.disambiguator,
                                                  .physical_lba = rv.physical_lba};
                                   if (rv.refcount > 1 && !m_refcounts.insert(rk, rv)) {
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
  RefcountKey dlo{.device_id = 0, .physical_lba = 0};
  RefcountKey dhi{.device_id = std::numeric_limits<std::uint16_t>::max(),
                  .physical_lba = std::numeric_limits<std::uint64_t>::max()};
  m_dirty_refcounts.range(dlo, dhi, [&](const RefcountKey& rk, std::uint8_t) noexcept {
    RefcountVal rv{};
    if (m_refcounts.get(rk, rv) && rv.refcount > 1) {
      if (auto r = put_main_record(refcount_key(rk.device_id, rk.physical_lba),
                                   std::as_bytes(std::span{&rv, 1}), next_gen, AllocClass::Reclaim,
                                   ValFlags::None,
                                   /*stage_wal=*/false);
          !r) {
        err = r;
        return false;
      }
    } else {
      if (auto er = erase_main_record(refcount_key(rk.device_id, rk.physical_lba), next_gen,
                                      AllocClass::Reclaim,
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
// subtree whose root node is already present in `live`. Secondary-device extents are routed into
// `*sec_dst` when provided.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::collect_tree_blocks(const TreePtr& root,
                                                         ExtentMap<Cache>& live,
                                                         ExtentMap<Cache>* reclaim_out,
                                                         SecondaryExtentSets* sec_dst) noexcept {
  return m_tree.walk_tree(
      root,
      [&](const TreePtr& ptr) noexcept -> Result<bool> {
        std::uint64_t nblks = ptr.primary_block_count();
        ExtentMap<Cache>& dst = (reclaim_out != nullptr) ? *reclaim_out : live;
        if (live.contains(ptr.lba, nblks)) {
          return false;
        }

        if (auto r = dst.insert(ptr.lba, nblks); !r) {
          return std::unexpected(r.error());
        }

        if (ptr.is_cross_dev_dup() && sec_dst != nullptr) {
          auto smap = sec_dst->get_or_create(ptr.mirror_device_id);
          if (!smap) {
            return std::unexpected(smap.error());
          }

          if (auto r = (*smap)->insert(ptr.mirror_lba, 1); !r) {
            return std::unexpected(r.error());
          }
        }

        return true;
      },
      [&](const Key& k, std::span<const std::byte> raw) noexcept -> Result<bool> {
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

        if (de->ext.physical_lba == 0 || de->ext.physical_len == 0) {
          return true;
        }

        if ((de->ext.physical_len % BLOCK_SIZE) != 0) {
          return std::unexpected(FsError::CorruptNode);
        }

        Result<void> stripe_err{};
        for_each_extent_stripe(*de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                        std::uint32_t s_blks) noexcept {
          if (!stripe_err || s_lba == 0 || s_blks == 0) {
            return;
          }

          if (s_dev != 0) {
            if (sec_dst == nullptr) {
              return;
            }

            auto dst_map = sec_dst->get_or_create(s_dev);
            if (!dst_map) {
              stripe_err = std::unexpected(dst_map.error());
              return;
            }

            if (auto r = (*dst_map)->insert(s_lba, s_blks); !r) {
              stripe_err = std::unexpected(r.error());
            }

            return;
          }

          ExtentMap<Cache>& dst = (reclaim_out != nullptr) ? *reclaim_out : live;
          if (auto r = dst.insert(s_lba, s_blks); !r) {
            stripe_err = std::unexpected(r.error());
          }
        });
        if (!stripe_err) {
          return std::unexpected(stripe_err.error());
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
  SecondaryExtentSets sec_live{m_cache};
  if (auto r = collect_tree_blocks(m_sb.main_root, live_blocks, nullptr, &sec_live); !r) {
    return r;
  }

  std::uint32_t remaining = 0;
  std::uint64_t max_gen = 0;
  std::uint64_t max_ext_gen = 0;
  FsError scan_err = FsError::Ok;
  if (!m_sb.snap_root.empty()) {
    Key lo = snapshot_key(0);
    Key hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    if (auto r = m_tree.scan_range(m_sb.snap_root, lo, hi,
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

                                     if (auto cr = collect_tree_blocks(sv.main_root, live_blocks,
                                                                       nullptr, &sec_live);
                                         !cr) {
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
  SecondaryExtentSets sec_reclaim{m_cache};
  if (auto r = collect_tree_blocks(dead_sv->main_root, live_blocks, &reclaim_blocks, &sec_reclaim);
      !r) {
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

  FsError sec_err = FsError::Ok;
  sec_reclaim.for_each([&](const std::uint16_t& dev_id, ExtentMap<Cache>* rmap) noexcept {
    if (rmap == nullptr || rmap->total_blocks() == 0) {
      return true;
    }

    if (ExtentMap<Cache>* lmap = sec_live.find(dev_id); lmap != nullptr) {
      if (auto r = rmap->subtract_from(*lmap); !r) {
        sec_err = r.error();
        return false;
      }
    }

    if (rmap->total_blocks() == 0) {
      return true;
    }

    auto slot_res = get_or_create_sec_alloc(dev_id);
    if (!slot_res) {
      sec_err = slot_res.error();
      return false;
    }

    SecondaryAllocSlot* slot = *slot_res;
    if (auto r = rmap->subtract_from(slot->reusable_frees); !r) {
      sec_err = r.error();
      return false;
    }

    if (auto r = rmap->subtract_from(slot->deferred_frees); !r) {
      sec_err = r.error();
      return false;
    }

    std::uint64_t reclaimed = rmap->total_blocks();
    if (reclaimed == 0) {
      return true;
    }

    if (auto r = slot->deferred_frees.merge_from(*rmap); !r) {
      sec_err = r.error();
      return false;
    }

    DeviceDescriptor desc{};
    if (m_devices.get(dev_id, desc)) {
      desc.allocated_blocks =
          desc.allocated_blocks >= reclaimed ? (desc.allocated_blocks - reclaimed) : 0;
      if (!m_devices.insert(dev_id, desc)) {
        sec_err = FsError::OutOfMemory;
        return false;
      }

      m_devices_dirty = true;
    }

    return true;
  });
  if (sec_err != FsError::Ok) {
    return std::unexpected(sec_err);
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
                                       .flags = sv.flags,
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
Result<void> Volume<Dev, Cache, Rt>::clear_reflink_destination(std::uint64_t dst_ino,
                                                               const InodeVal& dst,
                                                               std::uint64_t gen) noexcept {
  if (dst.blocks != 0) {
    return erase_all_extents(dst_ino, gen, AllocClass::User);
  }

  if (dst.size > 0 && quotas_enabled()) {
    auto delta = -static_cast<std::int64_t>(dst.size);
    if (auto q = quota_check_and_bill_bytes(dst.uid, delta, 0, gen, AllocClass::Reclaim); !q) {
      return q;
    }
  }

  auto er = erase_main_record(inline_key(dst_ino), gen, AllocClass::User);
  return (er || er.error() == FsError::NotFound) ? Result<void>{} : er;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reflink_encrypted_extent(std::uint64_t src_ino,
                                                              std::uint64_t dst_ino, const Key& k,
                                                              const DecodedExtent& de,
                                                              ValFlags src_flags,
                                                              std::uint64_t gen) noexcept {
  if (!m_unlocked) {
    return std::unexpected(FsError::Locked);
  }

  std::uint32_t log_blks = static_cast<std::uint32_t>(de.ext.logical_len / BLOCK_SIZE);
  if (log_blks == 0 || log_blks > MAX_EXTENT_BLOCKS || (de.ext.logical_len % BLOCK_SIZE) != 0) {
    return std::unexpected(FsError::CorruptNode);
  }

  AlignedPage<Cache> plain{m_cache, static_cast<std::size_t>(de.ext.logical_len)};
  if (!plain.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto plain_span = plain.span().first(static_cast<std::size_t>(de.ext.logical_len));
  if (auto rr =
          read_and_verify_extent_range(src_ino, k.offset_or_hash, de, src_flags, 0, plain_span);
      !rr) {
    ulib::crypto::secure_zero(plain.span());
    return rr;
  }

  auto resealed = write_transformed_extent(dst_ino, k.offset_or_hash, plain_span, AllocClass::User);
  ulib::crypto::secure_zero(plain.span());
  if (!resealed) {
    return std::unexpected(resealed.error());
  }

  auto [dst_de, dst_flags] = *resealed;
  Key dst_k = k;
  dst_k.object_id = dst_ino;
  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto dst_bytes = encode_extent_payload(dst_de, enc_buf);
  return put_main_record(dst_k, dst_bytes, gen, AllocClass::User, dst_flags);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reflink_unencrypted_extent(
    const InodeVal& src, const InodeVal& dst, const Key& k, const DecodedExtent& de,
    ValFlags src_flags, std::span<const std::byte> raw_payload, std::uint64_t gen) noexcept {
  if (!erebus::has_flag(src_flags, ValFlags::Unwritten) && de.ext.physical_len > 0) {
    RefcountKey prev_key{.device_id = de.ext.device_id, .physical_lba = de.ext.physical_lba};
    RefcountVal prev_rc{};
    bool was_exclusive = !m_refcounts.get(prev_key, prev_rc) || prev_rc.refcount <= 1;

    if (quotas_enabled()) {
      auto len = static_cast<std::int64_t>(de.ext.physical_len);
      if (was_exclusive) {
        if (auto qs = quota_check_and_bill_bytes(src.uid, -len, len, gen, AllocClass::Reclaim);
            !qs) {
          return qs;
        }
      }

      if (auto qd = quota_check_and_bill_bytes(dst.uid, 0, len, gen, AllocClass::User); !qd) {
        return qd;
      }
    }

    Result<void> rc_err{};
    for_each_extent_stripe(de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                   std::uint32_t s_blks) noexcept {
      if (rc_err) {
        if (auto rc = inc_extent_refcount(s_dev, s_lba, s_blks); !rc) {
          rc_err = rc;
        }
      }
    });
    if (!rc_err) {
      return rc_err;
    }
  }

  Key dst_k = k;
  dst_k.object_id = dst.object_id;
  return put_main_record(dst_k, raw_payload, gen, AllocClass::User, src_flags);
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  if (src_ino == dst_ino) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto cr = clear_reflink_destination(dst_ino, *dst, gen); !cr) {
    return cr;
  }

  if (src->blocks == 0) {
    if (src->size > 0) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
      auto rec = get_main_record(inline_key(src_ino), buf);
      if (!rec) {
        return std::unexpected(rec.error());
      }

      if (quotas_enabled()) {
        auto delta = static_cast<std::int64_t>(rec->second);
        if (auto q = quota_check_and_bill_bytes(dst->uid, delta, 0, gen, AllocClass::User); !q) {
          return q;
        }
      }

      if (auto r = put_main_record(inline_key(dst_ino), std::span{buf}.first(rec->second), gen,
                                   AllocClass::User);
          !r) {
        return r;
      }
    }
  } else {
    TreePtr src_root = m_sb.main_root;
    Key lo = extent_key(src_ino, 0, 0);
    Key hi = extent_key(src_ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    FsError clone_err = FsError::Ok;

    auto sr = m_tree.scan_range(
        src_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            clone_err = FsError::CorruptNode;
            return false;
          }

          ValFlags src_flags = dec->first.val_flags;
          // Encrypted extents bind per-inode keys and anti-swap AAD, so re-seal under dst_ino.
          auto r =
              erebus::has_flag(src_flags, ValFlags::Encrypted)
                  ? reflink_encrypted_extent(src_ino, dst_ino, k, *de, src_flags, gen)
                  : reflink_unencrypted_extent(*src, *dst, k, *de, src_flags, dec->second, gen);
          if (!r) {
            clone_err = r.error();
            return false;
          }

          return true;
        });
    if (!sr) {
      return sr;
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

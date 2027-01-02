export module erebus.orbis:volume_integrity;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_verify_and_collect_live(
    ExtentMap<Cache>& live, SecondaryExtentSets& sec_live) noexcept {
  auto verify_aux = [&](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    if (auto r = m_tree.verify_tree(root, /*bypass_cache=*/true); !r) {
      return r;
    }

    return m_tree.for_each_node(root, [&](const TreePtr& ptr) noexcept -> Result<void> {
      if (auto r = live.insert(ptr.lba, ptr.primary_block_count()); !r) {
        return r;
      }

      if (ptr.is_cross_dev_dup()) {
        auto smap = sec_live.get_or_create(ptr.mirror_device_id);
        if (!smap) {
          return std::unexpected(smap.error());
        }

        return (*smap)->insert(ptr.mirror_lba, 1);
      }

      return {};
    });
  };

  if (auto r = m_tree.verify_tree(m_sb.main_root, /*bypass_cache=*/true); !r) {
    return r;
  }

  if (auto r = collect_tree_blocks(m_sb.main_root, live, nullptr, &sec_live); !r) {
    return r;
  }

  for (const TreePtr* aux : {&m_sb.device_table_ptr, &m_sb.alloc_root, &m_sb.rmap_root}) {
    if (auto r = verify_aux(*aux); !r) {
      return r;
    }
  }

  if (m_sb.snap_root.empty()) {
    return {};
  }

  if (auto r = verify_aux(m_sb.snap_root); !r) {
    return r;
  }

  FsError snap_err = FsError::Ok;
  auto r = m_tree.scan_range(
      m_sb.snap_root, snapshot_key(0), snapshot_key(std::numeric_limits<std::uint32_t>::max()),
      [&](const Key& k, std::span<const std::byte> raw) noexcept {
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

        if (auto cb = collect_tree_blocks(sv.main_root, live, nullptr, &sec_live); !cb) {
          snap_err = cb.error();
          return false;
        }

        return true;
      });
  if (!r) {
    return r;
  }

  return snap_err == FsError::Ok ? Result<void>{} : std::unexpected(snap_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_check_allocator_bounds(
    const ExtentMap<Cache>& live, const SecondaryExtentSets& sec_live) noexcept {
  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);
  FsError alloc_err = FsError::Ok;
  live.for_each([&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    auto end = ulib::maths::checked_add(lba, count);
    if (!end || lba < data_start || *end > slots[2] || *end > m_sb.next_alloc_lba ||
        (lba <= slots[1] && slots[1] < *end) || m_reusable_frees.overlaps(lba, count)) {
      alloc_err = FsError::CorruptNode;
      return false;
    }

    return true;
  });
  if (alloc_err != FsError::Ok) {
    return std::unexpected(alloc_err);
  }

  sec_live.for_each([&](const std::uint16_t& dev_id, ExtentMap<Cache>* dev_live) noexcept {
    if (dev_live == nullptr) {
      return true;
    }

    DeviceDescriptor desc{};
    if (!m_devices.get(dev_id, desc)) {
      alloc_err = FsError::CorruptNode;
      return false;
    }

    SecondaryAllocSlot* slot = nullptr;
    (void)m_sec_allocs.get(dev_id, slot);
    dev_live->for_each([&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
      auto end = ulib::maths::checked_add(lba, count);
      if (!end || lba < 1 || *end > desc.total_blocks ||
          (slot != nullptr &&
           (*end > slot->next_alloc_lba || slot->reusable_frees.overlaps(lba, count)))) {
        alloc_err = FsError::CorruptNode;
        return false;
      }

      return true;
    });
    return alloc_err == FsError::Ok;
  });

  return alloc_err == FsError::Ok ? Result<void>{} : std::unexpected(alloc_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_verify_orphans() noexcept {
  auto root_ino = read_inode(ROOT_INODE_ID);
  if (!root_ino) {
    return std::unexpected(root_ino.error());
  }

  if (!root_ino->is_dir()) {
    return std::unexpected(FsError::CorruptNode);
  }

  FsError orphan_err = FsError::Ok;
  auto r = m_tree.scan_range(m_sb.main_root, orphan_key(0),
                             orphan_key(std::numeric_limits<std::uint64_t>::max()),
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

  return orphan_err == FsError::Ok ? Result<void>{} : std::unexpected(orphan_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_record_extent_refcounts(
    const DecodedExtent& de, RefcountMap& actual_refs, SecondaryExtentSets& sec_seen) noexcept {
  FsError rc_err = FsError::Ok;
  for_each_extent_stripe(de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                 std::uint32_t s_blks) noexcept {
    if (rc_err != FsError::Ok) {
      return;
    }

    if (s_dev != 0) {
      DeviceDescriptor desc{};
      auto end = ulib::maths::checked_add(s_lba, std::uint64_t{s_blks});
      if (!m_devices.get(s_dev, desc) || s_blks == 0 || s_lba < 1 || !end ||
          *end > desc.total_blocks) {
        rc_err = FsError::CorruptNode;
        return;
      }
    }

    RefcountKey rk{.device_id = s_dev, .physical_lba = s_lba};
    RefcountVal cur{};
    if (actual_refs.get(rk, cur)) {
      if (cur.block_count != s_blks) {
        rc_err = FsError::CorruptNode;
        return;
      }

      ++cur.refcount;
    } else {
      if (s_dev != 0) {
        auto dev_map = sec_seen.get_or_create(s_dev);
        if (!dev_map) {
          rc_err = dev_map.error();
          return;
        }

        if ((*dev_map)->overlaps(s_lba, s_blks)) {
          rc_err = FsError::CorruptNode;
          return;
        }

        if (auto ins = (*dev_map)->insert(s_lba, s_blks); !ins) {
          rc_err = ins.error();
          return;
        }
      }

      cur = RefcountVal{s_lba, s_blks, 1};
    }

    if (!actual_refs.insert(rk, cur)) {
      rc_err = FsError::OutOfMemory;
    }
  });

  return rc_err == FsError::Ok ? Result<void>{} : std::unexpected(rc_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_verify_refcounts_and_sec_extents() noexcept {
  RefcountMap actual_refs{PageCacheAllocator<Cache>{m_cache}};
  SecondaryExtentSets sec_seen{m_cache};
  FsError rc_err = FsError::Ok;

  Key ext_lo{};
  ext_lo.object_id = FIRST_USER_INODE_ID;
  ext_lo.record_type = RecordType::Inode;
  Key ext_hi{};
  ext_hi.object_id = std::numeric_limits<std::uint64_t>::max();
  ext_hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
  ext_hi.disambiguator = std::numeric_limits<std::uint16_t>::max();
  ext_hi.snapshot_id = std::numeric_limits<std::uint32_t>::max();
  ext_hi.record_type = RecordType::FreeExtent;

  auto r = m_tree.scan_range(
      m_sb.main_root, ext_lo, ext_hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
        if (k.record_type != RecordType::Extent) {
          return true;
        }

        auto dec = decode_val(raw);
        auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
        if (!dec || !de) {
          rc_err = FsError::CorruptNode;
          return false;
        }

        if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) ||
            de->ext.physical_lba == 0 || de->ext.physical_len == 0) {
          return true;
        }

        if ((de->ext.physical_len % BLOCK_SIZE) != 0) {
          rc_err = FsError::CorruptNode;
          return false;
        }

        if (auto rec = fsck_record_extent_refcounts(*de, actual_refs, sec_seen); !rec) {
          rc_err = rec.error();
          return false;
        }

        return true;
      });
  if (!r) {
    return r;
  }

  if (rc_err != FsError::Ok) {
    return std::unexpected(rc_err);
  }

  RefcountKey rc_all_lo{.device_id = 0, .physical_lba = 0};
  RefcountKey rc_all_hi{.device_id = std::numeric_limits<std::uint16_t>::max(),
                        .physical_lba = std::numeric_limits<std::uint64_t>::max()};
  actual_refs.range(
      rc_all_lo, rc_all_hi, [&](const RefcountKey& rk, const RefcountVal& actual) noexcept {
        RefcountVal tracked{};
        bool has_tracked = m_refcounts.get(rk, tracked) && tracked.refcount > 1;
        bool match = actual.refcount > 1 ? (has_tracked && tracked.refcount == actual.refcount &&
                                            tracked.block_count == actual.block_count)
                                         : !has_tracked;
        if (!match) {
          rc_err = FsError::CorruptNode;
          return false;
        }

        return true;
      });
  if (rc_err != FsError::Ok) {
    return std::unexpected(rc_err);
  }

  m_refcounts.range(rc_all_lo, rc_all_hi,
                    [&](const RefcountKey& rk, const RefcountVal& tracked) noexcept {
                      if (tracked.refcount <= 1) {
                        return true;
                      }

                      RefcountVal actual{};
                      if (!actual_refs.get(rk, actual) || actual.refcount != tracked.refcount ||
                          actual.block_count != tracked.block_count) {
                        rc_err = FsError::CorruptNode;
                        return false;
                      }

                      return true;
                    });

  return rc_err == FsError::Ok ? Result<void>{} : std::unexpected(rc_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsck_verify_quotas() noexcept {
  using QuotaMap =
      ulib::BPlusTree<std::uint64_t, QuotaVal, 256, PageCacheAllocator<Cache>, ulib::NoLock>;
  QuotaMap stored_quotas{PageCacheAllocator<Cache>{m_cache}};
  QuotaMap computed_quotas{PageCacheAllocator<Cache>{m_cache}};
  FsError q_err = FsError::Ok;

  Key q_lo{};
  q_lo.record_type = RecordType::Quota;
  Key q_hi{};
  q_hi.object_id = std::numeric_limits<std::uint64_t>::max();
  q_hi.record_type = RecordType::Quota;

  auto r = m_tree.scan_range(m_sb.main_root, q_lo, q_hi,
                             [&](const Key& k, std::span<const std::byte> raw) noexcept {
                               if (k.record_type != RecordType::Quota) {
                                 return true;
                               }

                               auto dec = decode_val(raw);
                               if (!dec || dec->second.size() != sizeof(QuotaVal)) {
                                 q_err = FsError::CorruptNode;
                                 return false;
                               }

                               QuotaVal stored{};
                               std::memcpy(&stored, dec->second.data(), sizeof(stored));
                               QuotaVal zeroed{};
                               if (!stored_quotas.insert(k.object_id, stored) ||
                                   !computed_quotas.insert(k.object_id, zeroed)) {
                                 q_err = FsError::OutOfMemory;
                                 return false;
                               }

                               return true;
                             });
  if (!r) {
    return r;
  }

  if (q_err != FsError::Ok) {
    return std::unexpected(q_err);
  }

  if (stored_quotas.empty()) {
    return {};
  }

  auto add_usage = [&](std::uint64_t qid, std::uint64_t inos, std::uint64_t excl,
                       std::uint64_t shared) noexcept {
    QuotaVal cur{};
    if (!computed_quotas.get(qid, cur)) {
      return;
    }

    cur.inode_count += inos;
    cur.exclusive_bytes += excl;
    cur.shared_bytes += shared;
    if (!computed_quotas.insert(qid, cur)) {
      q_err = FsError::OutOfMemory;
    }
  };

  Key scan_lo{};
  scan_lo.object_id = FIRST_USER_INODE_ID;
  scan_lo.record_type = RecordType::Inode;
  Key scan_hi{};
  scan_hi.object_id = std::numeric_limits<std::uint64_t>::max();
  scan_hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
  scan_hi.disambiguator = std::numeric_limits<std::uint16_t>::max();
  scan_hi.snapshot_id = std::numeric_limits<std::uint32_t>::max();
  scan_hi.record_type = static_cast<RecordType>(0xFF);

  std::uint64_t cur_ino = 0;
  std::uint32_t cur_uid = 0;
  bool have_ino = false;

  auto handle_record = [&](const Key& k, std::span<const std::byte> raw) noexcept -> bool {
    auto dec = decode_val(raw);
    if (!dec) {
      q_err = FsError::CorruptNode;
      return false;
    }

    if (k.record_type == RecordType::Inode) {
      if (dec->second.size() != sizeof(InodeVal)) {
        q_err = FsError::CorruptNode;
        return false;
      }

      InodeVal ino{};
      std::memcpy(&ino, dec->second.data(), sizeof(ino));
      cur_ino = k.object_id;
      cur_uid = ino.uid;
      have_ino = true;
      std::uint64_t inline_bytes = (ino.blocks == 0 && ino.size > 0) ? ino.size : 0;
      add_usage(VOLUME_QUOTA_ID, 1, inline_bytes, 0);
      if (cur_uid != 0) {
        add_usage(cur_uid, 1, inline_bytes, 0);
      }

      return q_err == FsError::Ok;
    }

    if (k.record_type != RecordType::Extent || !have_ino || k.object_id != cur_ino) {
      return true;
    }

    auto de = decode_extent_payload(dec->second);
    if (!de) {
      q_err = FsError::CorruptNode;
      return false;
    }

    if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) || de->ext.physical_len == 0) {
      return true;
    }

    RefcountKey rk{.device_id = de->ext.device_id, .physical_lba = de->ext.physical_lba};
    RefcountVal rc{};
    bool shared = m_refcounts.get(rk, rc) && rc.refcount > 1;
    std::uint64_t ex = shared ? 0 : de->ext.physical_len;
    std::uint64_t sh = shared ? de->ext.physical_len : 0;
    add_usage(VOLUME_QUOTA_ID, 0, ex, sh);
    if (cur_uid != 0) {
      add_usage(cur_uid, 0, ex, sh);
    }

    return q_err == FsError::Ok;
  };

  if (auto sr = m_tree.scan_range(m_sb.main_root, scan_lo, scan_hi, handle_record); !sr) {
    return sr;
  }

  if (q_err != FsError::Ok) {
    return std::unexpected(q_err);
  }

  stored_quotas.range(0, std::numeric_limits<std::uint64_t>::max(),
                      [&](const std::uint64_t& qid, const QuotaVal& stored) noexcept {
                        QuotaVal recomputed{};
                        if (!computed_quotas.get(qid, recomputed) ||
                            stored.exclusive_bytes != recomputed.exclusive_bytes ||
                            stored.shared_bytes != recomputed.shared_bytes ||
                            stored.inode_count != recomputed.inode_count) {
                          q_err = FsError::CorruptNode;
                          return false;
                        }

                        return true;
                      });
  return q_err == FsError::Ok ? Result<void>{} : std::unexpected(q_err);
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

  ExtentMap<Cache> live{m_cache};
  SecondaryExtentSets sec_live{m_cache};
  if (auto r = fsck_verify_and_collect_live(live, sec_live); !r) {
    return r;
  }

  if (auto r = fsck_check_allocator_bounds(live, sec_live); !r) {
    return r;
  }

  if (auto r = fsck_verify_orphans(); !r) {
    return r;
  }

  if (auto r = fsck_verify_refcounts_and_sec_extents(); !r) {
    return r;
  }

  if (quotas_enabled()) {
    return fsck_verify_quotas();
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<ScrubStats> Volume<Dev, Cache, Rt>::scrub(const ScrubOptions& opts) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (!m_read_only) {
    if (auto r = m_block_cache.flush_dirty(); !r) {
      return std::unexpected(r.error());
    }
  }

  ScrubStats stats{};
  std::uint64_t heals_before = m_tree.self_heal_count();
  std::uint64_t data_heals_before = m_data_self_heal_count;

  auto scrub_meta_tree = [&](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    return m_tree.verify_tree(root, opts.bypass_cache, &stats.metadata_nodes_checked);
  };

  if (auto r = scrub_meta_tree(m_sb.main_root); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = scrub_meta_tree(m_sb.device_table_ptr); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = scrub_meta_tree(m_sb.alloc_root); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = scrub_meta_tree(m_sb.rmap_root); !r) {
    return std::unexpected(r.error());
  }

  if (opts.verify_snapshots && !m_sb.snap_root.empty()) {
    if (auto r = scrub_meta_tree(m_sb.snap_root); !r) {
      return std::unexpected(r.error());
    }
  }

  if (opts.verify_data_checksums) {
    AlignedPage<Cache> buf{m_cache, MAX_EXTENT_BYTES};
    if (!buf.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto slots = superblock_slot_lbas(m_total_blocks);
    std::uint64_t data_start = first_data_lba(m_sb.wal_ring_start_lba, m_sb.wal_ring_blocks);

    auto scrub_extents_in_tree = [&](const TreePtr& root) noexcept -> Result<void> {
      Key lo{};
      lo.object_id = FIRST_USER_INODE_ID;
      lo.record_type = RecordType::Inode;

      Key hi{};
      hi.object_id = std::numeric_limits<std::uint64_t>::max();
      hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
      hi.disambiguator = std::numeric_limits<std::uint16_t>::max();
      hi.snapshot_id = std::numeric_limits<std::uint32_t>::max();
      hi.record_type = static_cast<RecordType>(0xFF);

      FsError io_err = FsError::Ok;
      auto sc = m_tree.scan_range(
          root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
            if (opts.max_extents > 0 && stats.extents_checked >= opts.max_extents) {
              return false;
            }

            if (k.record_type != RecordType::Extent) {
              return true;
            }

            auto dec = decode_val(raw);
            auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
            if (!dec || !de) {
              ++stats.checksum_errors;
              return true;
            }

            if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
              return true;
            }

            const ExtentPtr& ext = de->ext;
            if (ext.physical_lba == 0 || ext.physical_len == 0) {
              return true;
            }

            ++stats.extents_checked;
            if ((ext.physical_len % BLOCK_SIZE) != 0 || ext.physical_len > MAX_EXTENT_BYTES) {
              ++stats.checksum_errors;
              return true;
            }

            bool stripe_ok = true;
            for_each_extent_stripe(*de, [&](std::uint8_t, std::uint16_t s_dev, std::uint64_t s_lba,
                                            std::uint32_t s_blks) noexcept {
              if (!stripe_ok) {
                return;
              }

              if (s_dev == 0) {
                auto end_lba = ulib::maths::checked_add(s_lba, std::uint64_t{s_blks});
                if (!end_lba || s_lba < data_start || *end_lba > slots[2] ||
                    (s_lba <= slots[1] && slots[1] < *end_lba)) {
                  stripe_ok = false;
                }
              } else if constexpr (MultiDeviceTransport<Dev>) {
                auto geom = validate_device_io(s_dev, s_lba, s_blks,
                                               static_cast<std::size_t>(s_blks) * BLOCK_SIZE);
                if (!geom) {
                  stripe_ok = false;
                }
              } else {
                stripe_ok = false;
              }
            });
            if (!stripe_ok) {
              ++stats.checksum_errors;
              return true;
            }

            EncAlgo enc = extent_encryption(ext);
            if (!is_supported_enc_algo(enc)) {
              ++stats.checksum_errors;
              return true;
            }

            if (enc != EncAlgo::None && !m_unlocked) {
              ++stats.encrypted_extents_skipped_locked;
              return true;
            }

            if (enc != EncAlgo::None) {
              ++stats.encrypted_extents_checked;
            }

            auto phys_span = buf.span().first(ext.physical_len);
            auto vr = read_and_heal_extent_raw(k.object_id, k.offset_or_hash, *de,
                                               dec->first.val_flags, phys_span, opts.bypass_cache,
                                               /*decrypt_output=*/false);
            if (!vr) {
              if (vr.error() == FsError::ChecksumMismatch || vr.error() == FsError::AuthFailed ||
                  vr.error() == FsError::CorruptNode) {
                ++stats.checksum_errors;
              } else {
                io_err = vr.error();
                return false;
              }

              return true;
            }

            // read_and_heal_extent_raw returns as soon as the primary copy verifies;
            // also check secondary mirror replicas and EcRs parity so silent bit-rot
            // there is caught and healed before the primary fails.
            RedundancyProfile red = extent_redundancy(ext);
            std::uint32_t phys_blocks = ext.physical_len / BLOCK_SIZE;
            bool is_enc = enc != EncAlgo::None;
            if (red == RedundancyProfile::Mirror2 || red == RedundancyProfile::Mirror3) {
              AlignedPage<Cache> sec_buf{m_cache, ext.physical_len};
              if (!sec_buf.valid()) [[unlikely]] {
                io_err = FsError::OutOfMemory;
                return false;
              }

              std::uint32_t copies = (red == RedundancyProfile::Mirror3) ? 3u : 2u;
              for (std::uint32_t c = 1; c < copies; ++c) {
                std::uint16_t mirror_dev = (de->is_cross_device() && (c - 1) < de->replica_count)
                                               ? de->replicas[c - 1].device_id
                                               : ext.device_id;
                std::uint64_t mirror_lba =
                    (de->is_cross_device() && (c - 1) < de->replica_count)
                        ? de->replicas[c - 1].physical_lba
                        : (ext.physical_lba + static_cast<std::uint64_t>(c) * phys_blocks);
                DeviceDescriptor desc{};
                if (m_devices.get(mirror_dev, desc) && desc.state == DeviceState::Offline) {
                  continue;
                }

                auto sec_span = sec_buf.span().first(ext.physical_len);
                auto srr = read_blocks_on(mirror_dev, mirror_lba, phys_blocks, sec_span);
                bool matches =
                    srr && std::memcmp(sec_span.data(), phys_span.data(), ext.physical_len) == 0;
                if (!matches) {
                  if (!m_read_only &&
                      write_blocks_on(mirror_dev, mirror_lba, phys_blocks, phys_span,
                                      /*fua=*/true)) {
                    ++m_data_self_heal_count;
                  } else {
                    ++stats.checksum_errors;
                  }
                }
              }

              if (is_enc) {
                ulib::crypto::secure_zero(sec_buf.span());
              }
            } else if (red == RedundancyProfile::EcRs) {
              std::uint16_t parity_dev =
                  de->is_cross_device() ? de->replicas[0].device_id : ext.device_id;
              std::uint64_t parity_lba = de->is_cross_device() ? de->replicas[0].physical_lba
                                                               : (ext.physical_lba + phys_blocks);
              DeviceDescriptor desc{};
              if (!m_devices.get(parity_dev, desc) || desc.state != DeviceState::Offline) {
                AlignedPage<Cache> expected{m_cache, BLOCK_SIZE};
                AlignedPage<Cache> on_disk{m_cache, BLOCK_SIZE};
                if (!expected.valid() || !on_disk.valid()) [[unlikely]] {
                  io_err = FsError::OutOfMemory;
                  return false;
                }

                expected.zero();
                auto exp_span = expected.span().first(BLOCK_SIZE);
                for (std::uint32_t b = 0; b < phys_blocks; ++b) {
                  auto blk =
                      phys_span.subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
                  xor_block_inplace(exp_span.template first<BLOCK_SIZE>(),
                                    blk.template first<BLOCK_SIZE>());
                }

                auto prr = read_blocks_on(parity_dev, parity_lba, 1, on_disk.span());
                bool matches = prr && std::memcmp(on_disk.data(), expected.data(), BLOCK_SIZE) == 0;
                if (!matches) {
                  if (!m_read_only &&
                      write_blocks_on(parity_dev, parity_lba, 1, exp_span, /*fua=*/true)) {
                    ++m_data_self_heal_count;
                  } else {
                    ++stats.checksum_errors;
                  }
                }

                if (is_enc) {
                  ulib::crypto::secure_zero(expected.span());
                  ulib::crypto::secure_zero(on_disk.span());
                }
              }
            }

            return true;
          });
      if (!sc) {
        return std::unexpected(sc.error());
      }

      if (io_err != FsError::Ok) {
        return std::unexpected(io_err);
      }

      return {};
    };

    if (auto r = scrub_extents_in_tree(m_sb.main_root); !r) {
      return std::unexpected(r.error());
    }

    if (opts.verify_snapshots && !m_sb.snap_root.empty()) {
      Key sn_lo = snapshot_key(0);
      Key sn_hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
      FsError snap_err = FsError::Ok;
      auto sc = m_tree.scan_range(m_sb.snap_root, sn_lo, sn_hi,
                                  [&](const Key&, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    if (!dec || dec->second.size() != sizeof(SnapshotVal)) {
                                      snap_err = FsError::CorruptNode;
                                      return false;
                                    }

                                    SnapshotVal sv{};
                                    std::memcpy(&sv, dec->second.data(), sizeof(sv));
                                    if (auto vr = scrub_meta_tree(sv.main_root); !vr) {
                                      snap_err = vr.error();
                                      return false;
                                    }

                                    if (auto er = scrub_extents_in_tree(sv.main_root); !er) {
                                      snap_err = er.error();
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
    }
  }

  stats.metadata_self_heals = m_tree.self_heal_count() - heals_before;
  stats.data_self_heals = m_data_self_heal_count - data_heals_before;
  return stats;
}

}  // namespace orbis

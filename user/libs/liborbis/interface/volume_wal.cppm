export module erebus.orbis:volume_wal;

import std;
import erebus.libc;
export import :volume_decl;
import :format;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::configure_wal_shards() noexcept {
  std::uint32_t total = m_sb.wal_ring_blocks;
  m_active_wal_shards = (total >= WAL_SHARD_COUNT) ? WAL_SHARD_COUNT : 1;
  std::uint32_t per_shard = total / m_active_wal_shards;
  std::uint32_t rem = total % m_active_wal_shards;

  std::uint32_t offset = 0;
  for (std::uint32_t s = 0; s < WAL_SHARD_COUNT; ++s) {
    if (s < m_active_wal_shards) {
      std::uint32_t slots = per_shard + (s < rem ? 1 : 0);
      m_wal_shards[s].start_slot = offset;
      m_wal_shards[s].slot_count = slots;
      m_wal_shards[s].reset_for_epoch(m_sb.uuid, m_sb.generation, s);
      offset += slots;
    } else {
      m_wal_shards[s].start_slot = 0;
      m_wal_shards[s].slot_count = 0;
      m_wal_shards[s].stage.reset();
    }
  }

  m_current_wal_shard = 0;
  m_inode_causal.clear();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::init_wal_shards() noexcept {
  for (std::uint32_t s = 0; s < WAL_SHARD_COUNT; ++s) {
    if (!m_wal_shards[s].stage.init(m_cache)) {
      return false;
    }
  }

  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::record_inode_causal_dep(std::uint64_t ino) noexcept {
  std::uint32_t shard = m_current_wal_shard % m_active_wal_shards;
  CausalDep dep{};
  (void)m_inode_causal.get(ino, dep);
  dep.shard_mask |= (std::uint32_t{1} << shard);
  dep.lsn = m_next_lsn + 1;
  (void)m_inode_causal.insert(ino, dep);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::set_active_wal_shard(std::uint32_t shard_id) noexcept {
  m_current_wal_shard = shard_id % m_active_wal_shards;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<TreePtr> Volume<Dev, Cache, Rt>::build_alloc_tree(const ExtentMap<Cache>& persisted,
                                                         std::uint64_t next_gen) noexcept {
  // alloc_root nodes are never snapshot-shared.
  TreeAllocator alloc{*this, AllocClass::Reclaim, false, /*snapshot_aware=*/false};
  return m_tree.bulk_load_sorted(
      [&](auto&& add_item) noexcept -> Result<void> {
        std::array<FreeExtent, FREE_EXTENTS_PER_RECORD> chunk{};
        std::size_t fill = 0;
        std::uint64_t chunk_no = 0;
        Result<void> err{};

        persisted.for_each([&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
          chunk[fill++] = FreeExtent{lba, count};
          if (fill == FREE_EXTENTS_PER_RECORD) {
            auto bytes = std::as_bytes(std::span{chunk.data(), fill});
            if (auto r = add_item(free_extent_key(chunk_no++), bytes); !r) {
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
          auto bytes = std::as_bytes(std::span{chunk.data(), fill});
          return add_item(free_extent_key(chunk_no++), bytes);
        }

        return {};
      },
      next_gen, alloc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::load_alloc_tree() noexcept {
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  if (m_sb.alloc_root.empty()) {
    return {};
  }

  FsError load_err = FsError::Ok;
  Key lo = free_extent_key(0);
  Key hi = free_extent_key(std::numeric_limits<std::uint64_t>::max());
  auto r = m_tree.scan_range(
      m_sb.alloc_root, lo, hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
        if (raw.empty() || (raw.size() % sizeof(FreeExtent)) != 0) {
          load_err = FsError::CorruptNode;
          return false;
        }

        std::size_t n = raw.size() / sizeof(FreeExtent);
        for (std::size_t i = 0; i < n; ++i) {
          FreeExtent ext{};
          std::memcpy(&ext, raw.data() + i * sizeof(FreeExtent), sizeof(ext));
          if (ext.lba == 0 || ext.count == 0 || ext.lba >= m_total_blocks ||
              ext.count > m_total_blocks - ext.lba) {
            load_err = FsError::CorruptNode;
            return false;
          }

          if (auto ins = m_reusable_frees.insert(ext.lba, ext.count); !ins) {
            load_err = ins.error();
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

  auto carve_aux = [&](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    return m_tree.for_each_node(root, [this](const TreePtr& ptr) noexcept -> Result<void> {
      return m_reusable_frees.carve(ptr.lba, ptr.primary_block_count());
    });
  };

  if (auto r = carve_aux(m_sb.alloc_root); !r) {
    return r;
  }

  if (auto r = carve_aux(m_sb.device_table_ptr); !r) {
    return r;
  }

  if (auto r = carve_aux(m_sb.rmap_root); !r) {
    return r;
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
bool Volume<Dev, Cache, Rt>::validate_wal_frame_records(std::span<const std::byte> payload,
                                                        std::uint32_t expected_count) noexcept {
  std::size_t off = 0;
  std::uint32_t count = 0;
  while (off < payload.size()) {
    if (payload.size() - off < sizeof(WalRecordHeader)) {
      return false;
    }

    WalRecordHeader rh{};
    std::memcpy(&rh, payload.data() + off, sizeof(rh));
    off += sizeof(rh);
    if (rh.op == WalRecordOp::Put) {
      if (rh.val_len > payload.size() - off ||
          rh.val_len > CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES) {
        return false;
      }

      off += rh.val_len;
    } else if (rh.op != WalRecordOp::Erase || rh.val_len != 0) {
      return false;
    }

    ++count;
  }

  return count == expected_count;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::scan_wal_shard_frames(std::uint32_t shard_id,
                                                           std::span<std::byte> frame_buf,
                                                           WalFrameRef* refs,
                                                           std::size_t& ref_count,
                                                           std::uint64_t& max_lsn) noexcept {
  WalShard<Cache>& ws = m_wal_shards[shard_id];
  Checksum128 expected_prev = compute_wal_shard_seed(m_sb.uuid, m_sb.generation, shard_id);
  std::uint64_t shard_last_lsn = m_sb.last_global_lsn;

  for (std::uint32_t slot = 0; slot < ws.slot_count; ++slot) {
    std::uint64_t lba = m_sb.wal_ring_start_lba + ws.start_slot + slot;
    if (!read_block_direct(lba, frame_buf)) {
      break;
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_buf.data(), sizeof(hdr));
    if (hdr.magic != WAL_MAGIC || hdr.epoch_gen != m_sb.generation || hdr.shard_id != shard_id ||
        hdr.payload_bytes > BLOCK_SIZE - sizeof(WalFrameHeader) ||
        hdr.global_lsn <= shard_last_lsn || hdr.prev_frame_hash != expected_prev ||
        !erebus::has_flag(hdr.tx_flags(), WalFlags::Commit)) {
      break;
    }

    auto payload = frame_buf.subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
    if (compute_wal_frame_checksum(hdr, payload) != hdr.frame_checksum ||
        !validate_wal_frame_records(payload, hdr.record_count())) {
      break;
    }

    if (m_read_only) {
      return std::unexpected(FsError::ReadOnlyVolume);
    }

    refs[ref_count++] = WalFrameRef{hdr.global_lsn, lba, shard_id};
    shard_last_lsn = hdr.global_lsn;
    expected_prev = hdr.frame_checksum;
    max_lsn = std::max(max_lsn, hdr.global_lsn);
  }

  ws.last_hash = expected_prev;
  ws.last_lsn = shard_last_lsn;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reserve_wal_frame_blocks(
    std::span<const std::byte> payload, std::span<const std::uint64_t, 3> slots) noexcept {
  std::size_t off = 0;
  while (off < payload.size()) {
    WalRecordHeader rh{};
    std::memcpy(&rh, payload.data() + off, sizeof(rh));
    off += sizeof(rh);
    if (rh.op != WalRecordOp::Put) {
      continue;
    }

    auto val = payload.subspan(off, rh.val_len);
    off += rh.val_len;

    if (rh.key.record_type == RecordType::Inode) {
      if (rh.key.object_id >= m_sb.next_object_id) {
        m_sb.next_object_id = rh.key.object_id + 1;
      }

      continue;
    }

    if (rh.key.record_type != RecordType::Extent) {
      continue;
    }

    auto dec = decode_val(val);
    auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
    if (!dec || !de) {
      continue;
    }

    const ExtentPtr& ext = de->ext;
    if (!erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) && ext.physical_len > 0 &&
        ext.device_id == 0) {
      std::uint64_t ext_blocks = de->primary_stored_blocks();
      if (auto cr = m_reusable_frees.carve(ext.physical_lba, ext_blocks); !cr) {
        return std::unexpected(cr.error());
      }

      std::uint64_t end = ext.physical_lba + ext_blocks;
      if (end == slots[1]) {
        end = slots[1] + 1;
      }

      m_sb.next_alloc_lba = std::max(m_sb.next_alloc_lba, end);
    }

    if (ext.generation >= m_sb.next_extent_gen) {
      m_sb.next_extent_gen = ext.generation + 1;
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::apply_wal_frame_records(std::span<const std::byte> payload,
                                                             TreeAllocator& alloc) noexcept {
  std::size_t off = 0;
  while (off < payload.size()) {
    WalRecordHeader rh{};
    std::memcpy(&rh, payload.data() + off, sizeof(rh));
    off += sizeof(rh);
    if (rh.op == WalRecordOp::Put) {
      auto val = payload.subspan(off, rh.val_len);
      off += rh.val_len;
      auto root = m_tree.put(m_sb.main_root, rh.key, val, m_sb.generation + 1, alloc);
      if (!root) {
        return std::unexpected(root.error());
      }

      m_sb.main_root = *root;
      continue;
    }

    auto root = m_tree.erase(m_sb.main_root, rh.key, m_sb.generation + 1, alloc);
    if (root) {
      m_sb.main_root = *root;
    } else if (root.error() != FsError::NotFound) {
      return std::unexpected(root.error());
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::replay_wal_ring() noexcept {
  if (m_sb.wal_ring_blocks == 0) {
    return false;
  }

  configure_wal_shards();

  AlignedPage<Cache> frame_page{m_cache, BLOCK_SIZE};
  if (!frame_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::size_t max_frames = m_sb.wal_ring_blocks;
  AlignedPage<Cache> refs_page{m_cache, max_frames * sizeof(WalFrameRef)};
  if (!refs_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto* refs = reinterpret_cast<WalFrameRef*>(refs_page.data());
  std::size_t ref_count = 0;
  std::uint64_t max_lsn = m_sb.last_global_lsn;

  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    if (auto r = scan_wal_shard_frames(s, frame_page.span(), refs, ref_count, max_lsn); !r) {
      return std::unexpected(r.error());
    }
  }

  if (ref_count == 0) {
    m_next_lsn = m_sb.last_global_lsn;
    return false;
  }

  std::sort(refs, refs + ref_count, [](const WalFrameRef& a, const WalFrameRef& b) noexcept {
    return a.global_lsn < b.global_lsn;
  });

  // Reserve referenced extent blocks, extent generations, and inode IDs before B-tree writes.
  auto slots = superblock_slot_lbas(m_total_blocks);
  for (std::size_t i = 0; i < ref_count; ++i) {
    if (auto r = read_block_direct(refs[i].block_lba, frame_page.span()); !r) {
      return std::unexpected(r.error());
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
    auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
    if (auto r = reserve_wal_frame_blocks(payload, slots); !r) {
      return std::unexpected(r.error());
    }
  }

  // Pass 2: replay merged frames strictly in global_lsn order.
  TreeAllocator alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/true};
  for (std::size_t i = 0; i < ref_count; ++i) {
    if (auto r = read_block_direct(refs[i].block_lba, frame_page.span()); !r) {
      return std::unexpected(r.error());
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
    auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
    if (auto r = apply_wal_frame_records(payload, alloc); !r) {
      return std::unexpected(r.error());
    }
  }

  m_next_lsn = max_lsn;
  m_dirty = true;
  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::validate_superblock_geometry(
    const SuperBlock& sb, std::uint64_t device_blocks) const noexcept {
  if (sb.generation == 0 || sb.total_sectors < MIN_VOLUME_BLOCKS ||
      sb.total_sectors > device_blocks || sb.next_object_id < FIRST_USER_INODE_ID ||
      sb.wal_ring_blocks == 0) {
    return false;
  }

  auto slots = superblock_slot_lbas(sb.total_sectors);
  auto wal_end = ulib::maths::checked_add(sb.wal_ring_start_lba, std::uint64_t{sb.wal_ring_blocks});
  if (sb.wal_ring_start_lba != SB_SLOT0_LBA + 1 || !wal_end || *wal_end >= slots[1] ||
      sb.next_alloc_lba < *wal_end || sb.next_alloc_lba > slots[2]) {
    return false;
  }

  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::format(const FormatOptions& opts) noexcept {
  auto spb = sectors_per_block();
  if (!spb) [[unlikely]] {
    return std::unexpected(spb.error());
  }

  m_total_blocks = m_dev.total_sectors() / *spb;
  if (m_total_blocks < MIN_VOLUME_BLOCKS) {
    return std::unexpected(FsError::NoSpace);
  }

  lock_volume();

  if (!is_supported_enc_algo(opts.enc_algo)) [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  if (opts.enc_algo != EncAlgo::None && !opts.kek.has_value()) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (opts.compression != CompressionCodec::None && opts.compression != CompressionCodec::Lz4)
      [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  m_block_cache.reset();
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  m_tx_allocs.reset();
  m_open_refs.clear();
  m_inode_causal.clear();
  m_refcounts.clear();
  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  m_next_snap_id = 1;
  m_active_snap_count = 0;
  m_max_snap_gen = 0;
  m_max_snap_extent_gen = 0;
  clear_session_txs();
  m_inode_parent_hint.clear();
  m_inode_stream_hint.clear();
  m_rmap.clear();
  m_tx_depth = 0;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t seg_bytes = std::clamp(opts.segment_bytes, MIN_SEGMENT_BYTES, MAX_SEGMENT_BYTES);
  std::uint64_t seg_blocks = seg_bytes / BLOCK_SIZE;
  std::uint32_t wal_blocks = default_wal_ring_blocks(m_total_blocks);

  m_sb = SuperBlock{};
  m_sb.magic = SUPERBLOCK_MAGIC;
  m_sb.version = FORMAT_VERSION;
  m_sb.sector_size = BLOCK_SIZE;
  m_sb.segment_size_mib = static_cast<std::uint32_t>(seg_bytes / (1024 * 1024));
  m_sb.node_size_bytes = BLOCK_SIZE;
  m_rt.fill_random(m_sb.uuid);
  m_rt.fill_random(std::as_writable_bytes(std::span{m_sb.hash_seed}));
  m_sb.generation = 1;
  m_sb.last_global_lsn = 0;
  m_sb.total_sectors = m_total_blocks;
  m_sb.segment_sectors = seg_blocks;
  m_sb.total_segments = std::max(1ul, m_total_blocks / seg_blocks);
  m_sb.reserved_meta_segs =
      std::max(1ul, (m_sb.total_segments * std::clamp(opts.reserved_meta_percent, 3u, 5u)) / 100);
  m_sb.next_object_id = FIRST_USER_INODE_ID;
  m_sb.wal_ring_start_lba = SB_SLOT0_LBA + 1;
  m_sb.wal_ring_blocks = wal_blocks;
  m_sb.next_alloc_lba = first_data_lba(m_sb.wal_ring_start_lba, wal_blocks);
  m_sb.next_extent_gen = 1;
  m_sb.compat_flags = std::to_underlying(CompatFlags::DirSeqIndex | CompatFlags::WalV1);
  m_sb.ro_compat_flags = std::to_underlying(RoCompatFlags::None);
  m_sb.incompat_flags = std::to_underlying(
      IncompatFlags::Blake3Checksums | IncompatFlags::InlineData | IncompatFlags::ShadowExtents);
  m_sb.default_csum_algo = CsumAlgo::Blake3;
  m_sb.default_enc_algo = opts.enc_algo;
  m_sb.crypto = VolumeCryptoHeader{};
  m_sb.crypto.default_compression = opts.compression;
  m_sb.crypto.policy_flags = opts.policy_flags;

  if (opts.compression != CompressionCodec::None) {
    m_sb.incompat_flags |= std::to_underlying(IncompatFlags::Compression);
  }

  struct FormatKeyGuard {
    Volume& vol;
    bool committed{false};
    ~FormatKeyGuard() noexcept {
      if (!committed) {
        vol.lock_volume();
      }
    }
  } format_key_guard{*this};

  if (opts.enc_algo != EncAlgo::None) {
    m_sb.incompat_flags |= std::to_underlying(IncompatFlags::Encryption);
    m_sb.crypto.version = CRYPTO_HEADER_VERSION;
    m_sb.crypto.key_epoch = 1;

    VolumeKey smk{};
    m_rt.fill_random(smk);
    m_rt.fill_random(m_sb.crypto.smk_wrap_nonce);

    m_sb.crypto.wrapped_smk = smk;
    auto wrap_aad =
        build_smk_wrap_aad(m_sb.crypto.version, m_sb.crypto.key_epoch, m_sb.crypto.kek_epoch);
    if (!aead_seal_in_place(opts.enc_algo, *opts.kek, m_sb.crypto.smk_wrap_nonce, wrap_aad,
                            m_sb.crypto.wrapped_smk, m_sb.crypto.smk_wrap_tag)) [[unlikely]] {
      ulib::crypto::secure_zero(smk);
      ulib::crypto::secure_zero(m_sb.crypto.wrapped_smk);
      return std::unexpected(FsError::Unsupported);
    }

    m_smk = smk;
    m_unlocked = true;
    ulib::crypto::secure_zero(smk);
  }

  std::size_t lbl_len = std::min(opts.label.size(), m_sb.label.size() - 1);
  std::memcpy(m_sb.label.data(), opts.label.data(), lbl_len);
  m_sb.label[lbl_len] = '\0';

  m_reserved_blocks = compute_reserved_blocks(m_total_blocks, opts.reserved_meta_percent);
  configure_wal_shards();
  reset_alloc_groups();

  m_dup_meta = (opts.meta_redundancy == RedundancyProfile::DupMeta) ||
               erebus::has_flag(opts.policy_flags, VolumePolicyFlags::DupMeta);
  if (m_dup_meta) {
    m_sb.crypto.policy_flags |= VolumePolicyFlags::DupMeta;
  }

  m_tree.set_dup_meta(m_dup_meta);
  m_devices.clear();
  clear_sec_allocs();
  init_primary_device_descriptor();

  TreeAllocator alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
  auto empty_root = m_tree.create_empty_root(m_sb.generation, alloc);
  if (!empty_root) {
    return std::unexpected(empty_root.error());
  }

  m_sb.main_root = *empty_root;

  std::uint64_t now = m_rt.now_ns();
  InodeVal root_ino{};
  root_ino.object_id = ROOT_INODE_ID;
  root_ino.mode = MODE_IFDIR | 0755u;
  root_ino.nlink = 2;
  root_ino.atime_ns = now;
  root_ino.mtime_ns = now;
  root_ino.ctime_ns = now;
  root_ino.crtime_ns = now;
  root_ino.next_dir_seq = 1;

  auto r = put_main_record(inode_key(ROOT_INODE_ID), std::as_bytes(std::span{&root_ino, 1}),
                           m_sb.generation, AllocClass::Reclaim, ValFlags::None, false);
  if (!r) {
    return r;
  }

  // Merge any initial CoW-replaced blocks into m_reusable_frees and persist alloc_root.
  if (r = m_reusable_frees.merge_from(m_deferred_frees); !r) {
    return r;
  }

  m_deferred_frees.reset();

  auto persisted_alloc = build_alloc_tree(m_reusable_frees, m_sb.generation);
  if (!persisted_alloc) {
    return std::unexpected(persisted_alloc.error());
  }

  m_sb.alloc_root = *persisted_alloc;

  auto dev_root = build_device_table_tree(m_sb.generation);
  if (!dev_root) {
    return std::unexpected(dev_root.error());
  }

  m_sb.device_table_ptr = *dev_root;
  m_devices_dirty = false;

  AlignedPage<Cache> zero_page{m_cache};
  if (!zero_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  zero_page.zero();
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    r = write_block(m_sb.wal_ring_start_lba + m_wal_shards[s].start_slot, zero_page.span(), false);
    if (!r) {
      return r;
    }
  }

  if (r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (r = m_dev.flush(); !r) {
    return r;
  }

  m_sb.free_block_count = total_free_blocks();
  m_sb.sb_checksum = compute_superblock_checksum(m_sb);
  AlignedPage<Cache> sb_page{m_cache};
  if (!sb_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(sb_page.data(), &m_sb, sizeof(m_sb));
  for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
    if (auto wr = write_block(slot_lba, sb_page.span(), true); !wr) {
      return wr;
    }
  }

  m_next_lsn = 0;
  configure_wal_shards();
  m_mounted = true;
  m_read_only = false;
  m_dirty = false;
  m_dirty_since_ns = 0;
  m_dirty_timer_armed = false;
  format_key_guard.committed = true;
  return m_dev.flush();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::write_secondary_superblocks(
    std::span<const std::byte> sb_page) noexcept {
  if (!m_dup_meta || sb_page.size() < BLOCK_SIZE) {
    return;
  }

  if constexpr (MultiDeviceTransport<Dev>) {
    m_devices.range(1, std::numeric_limits<std::uint16_t>::max(),
                    [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                      if (desc.state != DeviceState::Online) {
                        return true;
                      }

                      std::uint32_t sec_sz = m_dev.device_sector_size(id);
                      if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) {
                        return true;
                      }

                      std::uint32_t spb = BLOCK_SIZE / sec_sz;
                      if (m_dev.device_total_sectors(id) < spb) {
                        return true;
                      }

                      (void)m_dev.write_device_sectors(id, 0, spb, sb_page.first(BLOCK_SIZE),
                                                       /*fua=*/true);
                      (void)m_dev.flush_device(id);
                      return true;
                    });
  } else {
    (void)sb_page;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::upgrade_live_dup_meta_locked(std::uint64_t next_gen) noexcept {
  if (!m_dup_meta || !select_dup_meta_mirror_device().has_value()) {
    return {};
  }

  std::uint64_t upgraded = 0;
  TreeAllocator main_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/true};
  auto new_main = m_tree.upgrade_dup_meta(m_sb.main_root, next_gen, main_alloc, upgraded);
  if (!new_main) {
    return std::unexpected(new_main.error());
  }

  m_sb.main_root = *new_main;
  if (!m_sb.snap_root.empty()) {
    TreeAllocator snap_alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
    auto new_snap = m_tree.upgrade_dup_meta(m_sb.snap_root, next_gen, snap_alloc, upgraded);
    if (!new_snap) {
      return std::unexpected(new_snap.error());
    }

    m_sb.snap_root = *new_snap;
  }

  m_devices_dirty = true;
  m_rmap_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::mount(bool read_only) noexcept {
  auto spb = sectors_per_block();
  const std::uint64_t dev_blocks = spb ? (m_dev.total_sectors() / *spb) : 0;
  if constexpr (!MultiDeviceTransport<Dev>) {
    if (!spb || dev_blocks < MIN_VOLUME_BLOCKS) {
      return std::unexpected(spb ? FsError::CorruptSuperblock : spb.error());
    }
  }

  m_total_blocks = dev_blocks;
  lock_volume();

  m_block_cache.reset();
  m_reusable_frees.reset();
  m_deferred_frees.reset();
  m_tx_frees.reset();
  m_tx_allocs.reset();
  m_open_refs.clear();
  m_inode_causal.clear();
  m_refcounts.clear();
  m_dirty_refcounts.clear();
  m_refcounts_dirty = false;
  m_next_snap_id = 1;
  m_active_snap_count = 0;
  m_max_snap_gen = 0;
  m_max_snap_extent_gen = 0;
  clear_session_txs();
  m_inode_parent_hint.clear();
  m_inode_stream_hint.clear();
  m_rmap.clear();
  m_tx_depth = 0;

  m_devices.clear();
  clear_sec_allocs();
  m_devices_dirty = false;
  m_dup_meta_upgrade_pending = false;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  struct SbCandidate {
    SuperBlock sb{};
    bool from_secondary{false};
  };

  ulib::Vector<SbCandidate> candidates{};
  if (spb && dev_blocks >= MIN_VOLUME_BLOCKS) {
    std::array<std::uint64_t, 5> probe_lbas{};
    std::size_t probe_count = 0;
    auto add_probe_lba = [&](std::uint64_t lba) noexcept {
      if (lba >= dev_blocks) {
        return;
      }

      for (std::size_t i = 0; i < probe_count; ++i) {
        if (probe_lbas[i] == lba) {
          return;
        }
      }

      if (probe_count < probe_lbas.size()) {
        probe_lbas[probe_count++] = lba;
      }
    };

    for (std::uint64_t slot_lba : superblock_slot_lbas(dev_blocks)) {
      add_probe_lba(slot_lba);
    }

    // If primary slot 0 indicates a shrunk volume, also probe its backup superblock slots.
    if (read_block_direct(SB_SLOT0_LBA, page.span())) {
      SuperBlock primary{};
      std::memcpy(&primary, page.data(), sizeof(primary));
      if (verify_superblock_checksum(primary) && primary.total_sectors >= MIN_VOLUME_BLOCKS &&
          primary.total_sectors < dev_blocks) {
        for (std::uint64_t slot_lba : superblock_slot_lbas(primary.total_sectors)) {
          add_probe_lba(slot_lba);
        }
      }
    }

    for (std::size_t i = 0; i < probe_count; ++i) {
      if (!read_block_direct(probe_lbas[i], page.span())) {
        continue;
      }

      SuperBlock cand{};
      std::memcpy(&cand, page.data(), sizeof(cand));
      if (!verify_superblock_checksum(cand)) {
        continue;
      }

      auto geom_ok = validate_superblock_geometry(cand, dev_blocks);
      if (!geom_ok || !*geom_ok) {
        continue;
      }

      (void)candidates.push_back(SbCandidate{.sb = cand, .from_secondary = false});
    }
  }

  if constexpr (MultiDeviceTransport<Dev>) {
    for (std::uint16_t id = 1; id <= 64; ++id) {
      std::uint32_t sec_sz = m_dev.device_sector_size(id);
      if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) {
        continue;
      }

      std::uint32_t sec_spb = BLOCK_SIZE / sec_sz;
      if (m_dev.device_total_sectors(id) < sec_spb) {
        continue;
      }

      if (!m_dev.read_device_sectors(id, 0, sec_spb, page.span())) {
        continue;
      }

      SuperBlock cand{};
      std::memcpy(&cand, page.data(), sizeof(cand));
      if (!verify_superblock_checksum(cand) || cand.total_sectors < MIN_VOLUME_BLOCKS) {
        continue;
      }

      if (!erebus::has_flag(cand.crypto.policy_flags, VolumePolicyFlags::DupMeta)) {
        continue;
      }

      (void)candidates.push_back(SbCandidate{.sb = cand, .from_secondary = true});
    }
  }

  if (candidates.empty()) {
    return std::unexpected(FsError::CorruptSuperblock);
  }

  std::sort(candidates.begin(), candidates.end(),
            [](const SbCandidate& a, const SbCandidate& b) noexcept {
              if (a.sb.generation != b.sb.generation) {
                return a.sb.generation > b.sb.generation;
              }

              return !a.from_secondary && b.from_secondary;
            });

  bool mounted_ok = false;
  bool recovered_from_secondary = false;
  FsError last_err = FsError::CorruptSuperblock;

  for (const SbCandidate& entry : candidates) {
    const SuperBlock& cand = entry.sb;
    auto incompat = static_cast<IncompatFlags>(cand.incompat_flags);
    if ((incompat & ~SUPPORTED_INCOMPAT_FLAGS) != IncompatFlags::None) {
      return std::unexpected(FsError::IncompatibleFeature);
    }

    m_block_cache.reset();
    m_sb = cand;
    m_total_blocks = cand.total_sectors;
    m_dup_meta = erebus::has_flag(m_sb.crypto.policy_flags, VolumePolicyFlags::DupMeta);
    m_tree.set_dup_meta(m_dup_meta);
    m_read_only = read_only || entry.from_secondary ||
                  (static_cast<RoCompatFlags>(cand.ro_compat_flags) & ~SUPPORTED_RO_COMPAT_FLAGS) !=
                      RoCompatFlags::None;
    m_reserved_blocks = compute_reserved_blocks(m_total_blocks, 4);

    auto root_ino = read_inode(ROOT_INODE_ID);
    if (!root_ino || !root_ino->is_dir()) {
      last_err = root_ino ? FsError::CorruptNode : root_ino.error();
      continue;
    }

    auto al = load_alloc_tree();
    if (!al && !entry.from_secondary) {
      last_err = al.error();
      continue;
    }

    auto rs = load_refcounts_and_snapshots();
    if (!rs) {
      last_err = rs.error();
      continue;
    }

    if (auto dt = load_device_table(); !dt) {
      last_err = dt.error();
      continue;
    }

    if (entry.from_secondary) {
      DeviceDescriptor dev0{};
      if (!m_devices.get(0, dev0)) {
        dev0.device_id = 0;
        dev0.total_blocks = m_total_blocks;
        dev0.sector_size = BLOCK_SIZE;
      }

      dev0.state = DeviceState::Offline;
      (void)m_devices.insert(0, dev0);
      refresh_device_caches();
    }

    if (auto sa = rebuild_secondary_allocators(); !sa) {
      last_err = sa.error();
      continue;
    }

    mounted_ok = true;
    recovered_from_secondary = entry.from_secondary;
    break;
  }

  if (!mounted_ok) {
    return std::unexpected(last_err);
  }

  reset_alloc_groups();

  m_mounted = true;
  m_dirty = false;
  m_dirty_since_ns = 0;
  m_dirty_timer_armed = false;

  bool did_replay = false;
  if (!recovered_from_secondary) {
    auto replayed = replay_wal_ring();
    if (!replayed) {
      m_mounted = false;
      return std::unexpected(replayed.error());
    }

    did_replay = *replayed;
    if (did_replay) {
      if (auto rs = load_refcounts_and_snapshots(); !rs) {
        m_mounted = false;
        return rs;
      }

      if (auto sa = rebuild_secondary_allocators(); !sa) {
        m_mounted = false;
        return sa;
      }
    }
  }

  std::size_t reclaimed = 0;
  if (!m_read_only) {
    auto rec = reclaim_orphans();
    if (!rec) {
      m_mounted = false;
      return std::unexpected(rec.error());
    }

    reclaimed = *rec;
  }

  if (!m_read_only && (did_replay || reclaimed > 0)) {
    struct MountRecoveryGuard {
      bool& flag;
      explicit MountRecoveryGuard(bool& f) noexcept : flag{f} { flag = true; }
      ~MountRecoveryGuard() noexcept { flag = false; }
    } recovery_guard{m_in_mount_recovery};

    if (auto s = sync(); !s) {
      m_mounted = false;
      return s;
    }
  }

  if (!m_sb.rmap_root.empty() && !did_replay && reclaimed == 0) {
    if (auto rm = load_rmap_tree(); !rm) {
      m_mounted = false;
      return rm;
    }
  } else if (!recovered_from_secondary) {
    if (auto rm = rebuild_rmap(); !rm) {
      m_mounted = false;
      return rm;
    }

    m_rmap_dirty = true;
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::flush_wal_shard(std::uint32_t shard_id) noexcept {
  std::uint32_t s = shard_id % m_active_wal_shards;
  WalShard<Cache>& ws = m_wal_shards[s];
  if (ws.stage.count == 0 && !ws.stage.overflowed) {
    return {};
  }

  if (ws.stage.overflowed || ws.write_cursor >= ws.slot_count) {
    return sync();
  }

  if (auto r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  AlignedPage<Cache> frame{m_cache, BLOCK_SIZE};
  if (!frame.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  frame.zero();

  WalFrameHeader hdr{};
  hdr.magic = WAL_MAGIC;
  hdr.payload_bytes = static_cast<std::uint32_t>(ws.stage.bytes);
  hdr.global_lsn = m_next_lsn + 1;
  hdr.epoch_gen = m_sb.generation;
  hdr.shard_id = s;
  hdr.tx_flags_and_count = WalFrameHeader::pack_flags_and_count(WalFlags::Commit, ws.stage.count);
  hdr.prev_frame_hash = ws.last_hash;

  auto payload_src = ws.stage.buf.span().first(ws.stage.bytes);
  hdr.frame_checksum = compute_wal_frame_checksum(hdr, payload_src);
  std::memcpy(frame.data(), &hdr, sizeof(WalFrameHeader));
  if (ws.stage.bytes > 0) {
    std::memcpy(frame.data() + sizeof(WalFrameHeader), payload_src.data(), ws.stage.bytes);
  }

  std::uint64_t target_lba = m_sb.wal_ring_start_lba + ws.start_slot + ws.write_cursor;
  if (auto r = write_block(target_lba, frame.span(), /*fua=*/true); !r) {
    return r;
  }

  m_next_lsn = hdr.global_lsn;
  ws.last_lsn = hdr.global_lsn;
  ws.last_hash = hdr.frame_checksum;
  ++ws.write_cursor;
  ws.stage.reset();
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsync_inode(std::uint64_t ino,
                                                 std::uint32_t shard_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  std::uint32_t target = shard_id % m_active_wal_shards;
  CausalDep dep{};
  if (m_inode_causal.get(ino, dep)) {
    for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
      if (s == target || (dep.shard_mask & (std::uint32_t{1} << s)) == 0) {
        continue;
      }

      if (auto r = flush_wal_shard(s); !r) {
        return r;
      }

      if (!m_dirty) {
        return {};
      }
    }
  }

  return flush_wal_shard(target);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fsync() noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  bool any_staged = false;
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    if (m_wal_shards[s].stage.overflowed ||
        m_wal_shards[s].write_cursor >= m_wal_shards[s].slot_count) {
      return sync();
    }

    if (m_wal_shards[s].stage.count > 0) {
      any_staged = true;
    }
  }

  if (!any_staged) {
    return sync();
  }

  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    if (auto r = flush_wal_shard(s); !r) {
      return r;
    }

    if (!m_dirty) {
      return {};
    }
  }

  return {};
}

// Seals epoch `next_gen`: flushes refcounts, rebuilds alloc_root, flushes dirty data, commits
// superblock with FUA, and only then invalidates/discards deferred blocks.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::checkpoint_epoch_locked(std::uint64_t next_gen) noexcept {
  if (m_dup_meta && m_dup_meta_upgrade_pending && select_dup_meta_mirror_device().has_value()) {
    m_dup_meta_upgrade_pending = false;
    if (auto ur = upgrade_live_dup_meta_locked(next_gen); !ur) {
      return ur;
    }
  }

  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return r;
  }

  auto free_aux_tree_with_mirrors = [this](const TreePtr& root) noexcept -> Result<void> {
    if (root.empty()) {
      return {};
    }

    return m_tree.for_each_node(root, [this](const TreePtr& ptr) noexcept -> Result<void> {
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
  };

  // Quarantine old alloc_root nodes as non-snapshot-shared so they recycle after SB FUA.
  if (auto walked = free_aux_tree_with_mirrors(m_sb.alloc_root); !walked) {
    return walked;
  }

  // Rebuild device_table_ptr if dirty, quarantining its old nodes until SB FUA.
  TreePtr new_device_root = m_sb.device_table_ptr;
  if (m_devices_dirty) {
    if (auto walked = free_aux_tree_with_mirrors(m_sb.device_table_ptr); !walked) {
      return walked;
    }

    auto rebuilt = build_device_table_tree(next_gen);
    if (!rebuilt) {
      return std::unexpected(rebuilt.error());
    }

    new_device_root = *rebuilt;
  }

  TreePtr new_rmap_root = m_sb.rmap_root;
  if (m_rmap_dirty || (m_sb.rmap_root.empty() && !m_rmap.empty())) {
    if (auto walked = free_aux_tree_with_mirrors(m_sb.rmap_root); !walked) {
      return walked;
    }

    auto rebuilt = build_rmap_tree(next_gen);
    if (!rebuilt) {
      return std::unexpected(rebuilt.error());
    }

    new_rmap_root = *rebuilt;
  }

  ExtentMap<Cache> persisted_frees{m_cache};
  if (auto r = persisted_frees.clone_from(m_reusable_frees); !r) {
    return r;
  }

  if (auto r = persisted_frees.merge_from(m_deferred_frees); !r) {
    return r;
  }

  if (auto r = persisted_frees.merge_from(m_tx_frees); !r) {
    return r;
  }

  auto new_alloc_root = build_alloc_tree(persisted_frees, next_gen);
  if (!new_alloc_root) {
    return std::unexpected(new_alloc_root.error());
  }

  // Build post-commit reusable set BEFORE committing SB G+1 so nothing after FUA can fail.
  ExtentMap<Cache> post_sync_reusable{m_cache};
  if (auto r = post_sync_reusable.clone_from(m_reusable_frees); !r) {
    return r;
  }

  if (auto r = post_sync_reusable.merge_from(m_deferred_frees); !r) {
    return r;
  }

  if (auto r = post_sync_reusable.merge_from(m_tx_frees); !r) {
    return r;
  }

  if (auto r = m_block_cache.flush_dirty(); !r) {
    return r;
  }

  if (auto r = flush_all_devices(); !r) {
    return r;
  }

  SuperBlock next_sb = m_sb;
  next_sb.generation = next_gen;
  next_sb.alloc_root = *new_alloc_root;
  next_sb.device_table_ptr = new_device_root;
  next_sb.rmap_root = new_rmap_root;
  next_sb.last_global_lsn = m_next_lsn;
  next_sb.wal_head_lsn = m_next_lsn;
  next_sb.free_block_count = bump_free_blocks() + post_sync_reusable.total_blocks();
  next_sb.sb_checksum = compute_superblock_checksum(next_sb);

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(page.data(), &next_sb, sizeof(next_sb));

  auto slots = superblock_slot_lbas(m_total_blocks);
  std::uint64_t target_slot = slots[next_sb.generation % 3];
  if (auto r = write_block(target_slot, page.span(), true); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  write_secondary_superblocks(page.span());

  m_sb = next_sb;
  m_devices_dirty = false;
  m_rmap_dirty = false;
  m_deferred_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    discard_range_best_effort(lba, count);
    return true;
  });
  m_tx_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
    m_block_cache.invalidate(lba, count);
    return true;
  });

  m_reusable_frees = std::move(post_sync_reusable);
  m_deferred_frees.reset();
  m_tx_frees.reset();
  commit_secondary_deferred_frees();

  configure_wal_shards();
  m_dirty = false;
  m_dirty_since_ns = 0;
  m_dirty_timer_armed = false;

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::sync() noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!m_dirty) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  if (auto r = checkpoint_epoch_locked(m_sb.generation + 1); !r) {
    return r;
  }

  return tx.commit();
}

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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::unlock_volume(VolumeKeyView kek) noexcept {
  if (!m_mounted) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (!is_encrypted()) {
    return {};
  }

  if (!is_encrypted_enc_algo(m_sb.default_enc_algo) || m_sb.crypto.version != CRYPTO_HEADER_VERSION)
      [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  VolumeKey candidate = m_sb.crypto.wrapped_smk;
  auto wrap_aad =
      build_smk_wrap_aad(m_sb.crypto.version, m_sb.crypto.key_epoch, m_sb.crypto.kek_epoch);
  bool ok = aead_open_in_place(m_sb.default_enc_algo, kek, m_sb.crypto.smk_wrap_nonce, wrap_aad,
                               candidate, m_sb.crypto.smk_wrap_tag);
  if (!ok) [[unlikely]] {
    ulib::crypto::secure_zero(candidate);
    return std::unexpected(FsError::AuthFailed);
  }

  m_smk = candidate;
  m_unlocked = true;
  ulib::crypto::secure_zero(candidate);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::lock_volume() noexcept {
  ulib::crypto::secure_zero(m_smk);
  m_unlocked = false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rotate_kek(VolumeKeyView old_kek,
                                                VolumeKeyView new_kek) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!is_encrypted()) [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  if (!m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  if (!is_encrypted_enc_algo(m_sb.default_enc_algo) || m_sb.crypto.version != CRYPTO_HEADER_VERSION)
      [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  if (m_sb.crypto.kek_epoch == std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(FsError::NoSpace);
  }

  VolumeKey candidate = m_sb.crypto.wrapped_smk;
  auto old_aad =
      build_smk_wrap_aad(m_sb.crypto.version, m_sb.crypto.key_epoch, m_sb.crypto.kek_epoch);
  bool ok = aead_open_in_place(m_sb.default_enc_algo, old_kek, m_sb.crypto.smk_wrap_nonce, old_aad,
                               candidate, m_sb.crypto.smk_wrap_tag);
  bool same_smk = ulib::crypto::equal_constant_time(candidate, m_smk);
  ulib::crypto::secure_zero(candidate);
  if (!ok || !same_smk) [[unlikely]] {
    return std::unexpected(FsError::AuthFailed);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  // Only kek_epoch changes; key_epoch stays fixed so existing extent keys/AAD stay valid.
  std::uint32_t new_kek_epoch = m_sb.crypto.kek_epoch + 1;
  std::array<std::byte, 24> new_nonce{};
  m_rt.fill_random(new_nonce);
  VolumeKey wrapped = m_smk;
  Checksum128 new_tag{};
  auto new_aad = build_smk_wrap_aad(m_sb.crypto.version, m_sb.crypto.key_epoch, new_kek_epoch);
  if (!aead_seal_in_place(m_sb.default_enc_algo, new_kek, new_nonce, new_aad, wrapped, new_tag))
      [[unlikely]] {
    ulib::crypto::secure_zero(wrapped);
    return std::unexpected(FsError::Unsupported);
  }

  m_sb.crypto.kek_epoch = new_kek_epoch;
  m_sb.crypto.smk_wrap_nonce = new_nonce;
  m_sb.crypto.wrapped_smk = wrapped;
  m_sb.crypto.smk_wrap_tag = new_tag;
  m_dirty = true;

  if (auto r = checkpoint_epoch_locked(m_sb.generation + 1); !r) {
    return r;
  }

  // Overwrite all 3 superblock slots so no backup retains the old KEK wrap.
  AlignedPage<Cache> sb_page{m_cache};
  if (!sb_page.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(sb_page.data(), &m_sb, sizeof(m_sb));
  auto slots = superblock_slot_lbas(m_total_blocks);
  for (std::size_t i = slots.size(); i > 0; --i) {
    if (auto r = write_block(slots[i - 1], sb_page.span(), /*fua=*/true); !r) {
      return r;
    }
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  write_secondary_superblocks(sb_page.span());

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_volume_compression(CompressionCodec codec) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  if (codec != CompressionCodec::None && codec != CompressionCodec::Lz4) [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  m_sb.crypto.default_compression = codec;
  if (codec != CompressionCodec::None) {
    m_sb.incompat_flags |= static_cast<std::uint64_t>(IncompatFlags::Compression);
  }

  m_dirty = true;
  return sync();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_strict_confidential(bool enabled) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  if (enabled) {
    m_sb.crypto.policy_flags = m_sb.crypto.policy_flags | VolumePolicyFlags::StrictConfidential;
  } else {
    m_sb.crypto.policy_flags = m_sb.crypto.policy_flags & ~VolumePolicyFlags::StrictConfidential;
  }

  m_dirty = true;
  return sync();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<PressureReclaimStats> Volume<Dev, Cache, Rt>::handle_memory_pressure_locked(
    MemoryPressure level) noexcept {
  PressureReclaimStats out{};
  m_block_cache.set_prefetch_enabled(level == MemoryPressure::None || level == MemoryPressure::Low);
  if (!m_mounted || level == MemoryPressure::None) {
    return out;
  }

  auto before = m_block_cache.stats();
  std::size_t cap = before.capacity;

  switch (level) {
    case MemoryPressure::None:
      return out;

    case MemoryPressure::Low: {
      // Gently trim 25% of clean pages (Small FIFO first) without touching dirty pages.
      std::size_t target = std::max<std::size_t>(1, cap / 4);
      out.reclaimed_clean_pages = m_block_cache.reclaim_clean_pages(target);
      if (out.reclaimed_clean_pages > 0) {
        ++m_pressure_reclaims;
      }

      return out;
    }

    case MemoryPressure::Medium: {
      // Flush dirty writeback pages (outside nested tx), then reclaim 50% of clean pages.
      if (!m_read_only && m_tx_depth == 0 && before.dirty_pages > 0) {
        if (auto r = m_block_cache.flush_dirty(); !r) {
          return std::unexpected(r.error());
        }

        out.flushed_dirty_pages = m_block_cache.stats().dirty_flushes - before.dirty_flushes;
      }

      std::size_t target = std::max<std::size_t>(1, cap / 2);
      out.reclaimed_clean_pages = m_block_cache.reclaim_clean_pages(target);
      if (out.flushed_dirty_pages > 0 || out.reclaimed_clean_pages > 0) {
        ++m_pressure_reclaims;
      }

      return out;
    }

    case MemoryPressure::Critical: {
      // Full dirty checkpoint (outside nested tx), then drop all clean unpinned pages.
      if (!m_read_only && m_tx_depth == 0) {
        if (m_dirty) {
          if (auto r = sync(); !r) {
            return std::unexpected(r.error());
          }

          out.flushed_dirty_pages = m_block_cache.stats().dirty_flushes - before.dirty_flushes;
          out.synced_epoch = true;
        } else if (before.dirty_pages > 0) {
          if (auto r = m_block_cache.flush_dirty(); !r) {
            return std::unexpected(r.error());
          }

          out.flushed_dirty_pages = m_block_cache.stats().dirty_flushes - before.dirty_flushes;
        }
      }

      auto pre_drop = m_block_cache.stats();
      m_block_cache.drop_caches();
      auto post_drop = m_block_cache.stats();
      if (pre_drop.cached_pages > post_drop.cached_pages) {
        out.reclaimed_clean_pages = pre_drop.cached_pages - post_drop.cached_pages;
      }

      if (out.flushed_dirty_pages > 0 || out.reclaimed_clean_pages > 0 || out.synced_epoch) {
        ++m_pressure_reclaims;
      }

      return out;
    }
  }

  return out;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<PressureReclaimStats> Volume<Dev, Cache, Rt>::handle_memory_pressure(
    MemoryPressure level) noexcept {
  m_block_cache.set_prefetch_enabled(level == MemoryPressure::None || level == MemoryPressure::Low);
  if (!m_mounted || level == MemoryPressure::None || m_in_throttle) {
    return PressureReclaimStats{};
  }

  struct ThrottleGuard {
    bool& flag;
    explicit ThrottleGuard(bool& f) noexcept : flag{f} { flag = true; }
    ~ThrottleGuard() noexcept { flag = false; }
  } guard{m_in_throttle};

  return handle_memory_pressure_locked(level);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<PressureReclaimStats> Volume<Dev, Cache, Rt>::poll_memory_pressure() noexcept {
  if constexpr (MemoryPressureRuntime<Rt>) {
    MemoryPressure level = m_rt.memory_pressure();
    m_block_cache.set_prefetch_enabled(level == MemoryPressure::None ||
                                       level == MemoryPressure::Low);
    if (level != MemoryPressure::None) {
      return handle_memory_pressure(level);
    }
  }

  return PressureReclaimStats{};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::maybe_throttle_writeback() noexcept {
  if (!m_mounted || m_read_only || m_tx_depth != 0 || m_in_throttle) {
    return {};
  }

  struct ThrottleGuard {
    bool& flag;
    explicit ThrottleGuard(bool& f) noexcept : flag{f} { flag = true; }
    ~ThrottleGuard() noexcept { flag = false; }
  } guard{m_in_throttle};

  // Honor kernel/runtime memory-pressure bell first if supported.
  if constexpr (MemoryPressureRuntime<Rt>) {
    MemoryPressure level = m_rt.memory_pressure();
    m_block_cache.set_prefetch_enabled(level == MemoryPressure::None ||
                                       level == MemoryPressure::Low);
    if (level != MemoryPressure::None) {
      auto r = handle_memory_pressure_locked(level);
      if (!r) {
        return std::unexpected(r.error());
      }

      if (level == MemoryPressure::Critical) {
        return {};
      }
    }
  }

  if (!m_throttle_policy.enabled) {
    return {};
  }

  auto st = m_block_cache.stats();
  if (st.capacity == 0) {
    return {};
  }

  std::uint64_t dirty_pct = (st.dirty_pages * 100ul) / st.capacity;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t epoch_age =
      (m_dirty && m_dirty_timer_armed && now > m_dirty_since_ns) ? (now - m_dirty_since_ns) : 0;

  // Hard watermark or dirty-epoch age exceeded -> full checkpoint (when auto_checkpoint is on).
  if (m_throttle_policy.auto_checkpoint && m_dirty &&
      (dirty_pct >= m_throttle_policy.hard_dirty_percent ||
       (m_throttle_policy.max_epoch_age_ns > 0 &&
        epoch_age >= m_throttle_policy.max_epoch_age_ns))) {
    auto r = sync();
    if (r) {
      ++m_throttled_syncs;
    }

    return r;
  }

  // Soft watermark -> flush dirty CoW pages to media without advancing the superblock.
  if (st.dirty_pages > 0 && dirty_pct >= m_throttle_policy.soft_dirty_percent) {
    auto r = m_block_cache.flush_dirty();
    if (r) {
      ++m_throttled_flushes;
    }

    return r;
  }

  return {};
}
}  // namespace orbis

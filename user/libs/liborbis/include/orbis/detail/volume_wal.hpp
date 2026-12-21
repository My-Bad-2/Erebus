#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>

#include "math/maths.hpp"
#include "orbis/volume.hpp"

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::configure_wal_shards() noexcept {
  const std::uint32_t total = m_sb.wal_ring_blocks;
  m_active_wal_shards = (total >= WAL_SHARD_COUNT) ? WAL_SHARD_COUNT : 1;
  const std::uint32_t per_shard = total / m_active_wal_shards;
  const std::uint32_t rem = total % m_active_wal_shards;

  std::uint32_t offset = 0;
  for (std::uint32_t s = 0; s < WAL_SHARD_COUNT; ++s) {
    if (s < m_active_wal_shards) {
      const std::uint32_t slots = per_shard + (s < rem ? 1 : 0);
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
  const std::uint32_t shard = m_current_wal_shard % m_active_wal_shards;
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
            const auto bytes = std::as_bytes(std::span{chunk.data(), fill});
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
          const auto bytes = std::as_bytes(std::span{chunk.data(), fill});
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
  const Key lo = free_extent_key(0);
  const Key hi = free_extent_key(std::numeric_limits<std::uint64_t>::max());
  auto r = m_tree.scan_range(
      m_sb.alloc_root, lo, hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
        if (raw.empty() || (raw.size() % sizeof(FreeExtent)) != 0) {
          load_err = FsError::CorruptNode;
          return false;
        }

        const std::size_t n = raw.size() / sizeof(FreeExtent);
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

  return m_tree.for_each_node(m_sb.alloc_root,
                              [this](std::uint64_t lba, std::uint64_t) noexcept -> Result<void> {
                                return m_reusable_frees.carve(lba, 1);
                              });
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

  struct ValidFrameRef {
    std::uint64_t global_lsn{0};
    std::uint64_t block_lba{0};
    std::uint32_t shard_id{0};
  };

  const std::size_t max_frames = m_sb.wal_ring_blocks;
  AlignedPage<Cache> refs_page{m_cache, max_frames * sizeof(ValidFrameRef)};
  if (!refs_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto* refs = reinterpret_cast<ValidFrameRef*>(refs_page.data());
  std::size_t ref_count = 0;
  std::uint64_t max_lsn = m_sb.last_global_lsn;

  // Pass 1: validate each shard's hash-chained prefix independently.
  for (std::uint32_t s = 0; s < m_active_wal_shards; ++s) {
    WalShard<Cache>& ws = m_wal_shards[s];
    Checksum128 expected_prev = compute_wal_shard_seed(m_sb.uuid, m_sb.generation, s);
    std::uint64_t shard_last_lsn = m_sb.last_global_lsn;

    for (std::uint32_t slot = 0; slot < ws.slot_count; ++slot) {
      const std::uint64_t lba = m_sb.wal_ring_start_lba + ws.start_slot + slot;
      if (!read_block_direct(lba, frame_page.span())) {
        break;
      }

      WalFrameHeader hdr{};
      std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
      if (hdr.magic != WAL_MAGIC || hdr.epoch_gen != m_sb.generation || hdr.shard_id != s ||
          hdr.payload_bytes > BLOCK_SIZE - sizeof(WalFrameHeader) ||
          hdr.global_lsn <= shard_last_lsn || hdr.prev_frame_hash != expected_prev ||
          !erebus::has_flag(hdr.tx_flags(), WalFlags::Commit)) {
        break;
      }

      const auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
      if (compute_wal_frame_checksum(hdr, payload) != hdr.frame_checksum) {
        break;
      }

      std::size_t off = 0;
      std::uint32_t count = 0;
      bool frame_ok = true;
      while (off < payload.size()) {
        if (payload.size() - off < sizeof(WalRecordHeader)) {
          frame_ok = false;
          break;
        }

        WalRecordHeader rh{};
        std::memcpy(&rh, payload.data() + off, sizeof(rh));
        off += sizeof(rh);
        if (rh.op == WalRecordOp::Put) {
          if (rh.val_len > payload.size() - off ||
              rh.val_len > CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES) {
            frame_ok = false;
            break;
          }

          off += rh.val_len;
        } else if (rh.op != WalRecordOp::Erase || rh.val_len != 0) {
          frame_ok = false;
          break;
        }

        ++count;
      }

      if (!frame_ok || count != hdr.record_count()) {
        break;
      }

      if (m_read_only) {
        return std::unexpected(FsError::ReadOnlyVolume);
      }

      refs[ref_count++] = ValidFrameRef{
          .global_lsn = hdr.global_lsn,
          .block_lba = lba,
          .shard_id = s,
      };
      shard_last_lsn = hdr.global_lsn;
      expected_prev = hdr.frame_checksum;
      if (hdr.global_lsn > max_lsn) {
        max_lsn = hdr.global_lsn;
      }
    }

    ws.last_hash = expected_prev;
    ws.last_lsn = shard_last_lsn;
  }

  if (ref_count == 0) {
    m_next_lsn = m_sb.last_global_lsn;
    return false;
  }

  std::sort(refs, refs + ref_count, [](const ValidFrameRef& a, const ValidFrameRef& b) noexcept {
    return a.global_lsn < b.global_lsn;
  });

  // Reserve referenced extent blocks, extent generations, and inode IDs before B-tree writes.
  const auto slots = superblock_slot_lbas(m_total_blocks);
  for (std::size_t i = 0; i < ref_count; ++i) {
    if (auto r = read_block_direct(refs[i].block_lba, frame_page.span()); !r) {
      return std::unexpected(r.error());
    }

    WalFrameHeader hdr{};
    std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
    const auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);

    std::size_t off = 0;
    while (off < payload.size()) {
      WalRecordHeader rh{};
      std::memcpy(&rh, payload.data() + off, sizeof(rh));
      off += sizeof(rh);
      if (rh.op != WalRecordOp::Put) {
        continue;
      }

      const auto val = payload.subspan(off, rh.val_len);
      off += rh.val_len;

      if (rh.key.record_type == RecordType::Extent) {
        if (auto dec = decode_val(val); dec && dec->second.size() == sizeof(ExtentPtr)) {
          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (!erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) &&
              ext.physical_len > 0) {
            const std::uint64_t ext_blocks = ext.physical_len / BLOCK_SIZE;
            if (auto cr = m_reusable_frees.carve(ext.physical_lba, ext_blocks); !cr) {
              return std::unexpected(cr.error());
            }

            std::uint64_t end = ext.physical_lba + ext_blocks;
            if (end == slots[1]) {
              end = slots[1] + 1;
            }

            if (end > m_sb.next_alloc_lba) {
              m_sb.next_alloc_lba = end;
            }
          }

          if (ext.generation >= m_sb.next_extent_gen) {
            m_sb.next_extent_gen = ext.generation + 1;
          }
        }
      } else if (rh.key.record_type == RecordType::Inode &&
                 rh.key.object_id >= m_sb.next_object_id) {
        m_sb.next_object_id = rh.key.object_id + 1;
      }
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
    const auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);

    std::size_t off = 0;
    while (off < payload.size()) {
      WalRecordHeader rh{};
      std::memcpy(&rh, payload.data() + off, sizeof(rh));
      off += sizeof(rh);
      if (rh.op == WalRecordOp::Put) {
        const auto val = payload.subspan(off, rh.val_len);
        off += rh.val_len;
        auto root = m_tree.put(m_sb.main_root, rh.key, val, m_sb.generation + 1, alloc);
        if (!root) {
          return std::unexpected(root.error());
        }

        m_sb.main_root = *root;
      } else {
        auto root = m_tree.erase(m_sb.main_root, rh.key, m_sb.generation + 1, alloc);
        if (root) {
          m_sb.main_root = *root;
        } else if (root.error() != FsError::NotFound) {
          return std::unexpected(root.error());
        }
      }
    }
  }

  m_next_lsn = max_lsn;
  m_dirty = true;
  return true;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::validate_superblock_geometry(
    const SuperBlock& sb) const noexcept {
  if (sb.generation == 0 || sb.total_sectors != m_total_blocks ||
      sb.next_object_id < FIRST_USER_INODE_ID || sb.wal_ring_blocks == 0) {
    return false;
  }

  const auto slots = superblock_slot_lbas(m_total_blocks);
  const auto wal_end =
      ulib::maths::checked_add(sb.wal_ring_start_lba, std::uint64_t{sb.wal_ring_blocks});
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
  m_tx_depth = 0;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  const std::uint64_t seg_bytes =
      std::clamp(opts.segment_bytes, MIN_SEGMENT_BYTES, MAX_SEGMENT_BYTES);
  const std::uint64_t seg_blocks = seg_bytes / BLOCK_SIZE;
  const std::uint32_t wal_blocks = default_wal_ring_blocks(m_total_blocks);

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
  m_sb.total_segments = std::max<std::uint64_t>(1, m_total_blocks / seg_blocks);
  m_sb.reserved_meta_segs = std::max<std::uint64_t>(
      1, (m_sb.total_segments * std::clamp(opts.reserved_meta_percent, 3u, 5u)) / 100);
  m_sb.next_object_id = FIRST_USER_INODE_ID;
  m_sb.wal_ring_start_lba = SB_SLOT0_LBA + 1;
  m_sb.wal_ring_blocks = wal_blocks;
  m_sb.next_alloc_lba = first_data_lba(m_sb.wal_ring_start_lba, wal_blocks);
  m_sb.next_extent_gen = 1;
  m_sb.compat_flags = static_cast<std::uint64_t>(CompatFlags::DirSeqIndex | CompatFlags::WalV1);
  m_sb.ro_compat_flags = static_cast<std::uint64_t>(RoCompatFlags::None);
  m_sb.incompat_flags = static_cast<std::uint64_t>(
      IncompatFlags::Blake3Checksums | IncompatFlags::InlineData | IncompatFlags::ShadowExtents);
  m_sb.default_csum_algo = CsumAlgo::Blake3;
  m_sb.default_enc_algo = EncAlgo::None;

  const std::size_t lbl_len = std::min(opts.label.size(), m_sb.label.size() - 1);
  std::memcpy(m_sb.label.data(), opts.label.data(), lbl_len);
  m_sb.label[lbl_len] = '\0';

  m_reserved_blocks = compute_reserved_blocks(m_total_blocks, opts.reserved_meta_percent);
  configure_wal_shards();

  TreeAllocator alloc{*this, AllocClass::Reclaim, true, /*snapshot_aware=*/false};
  auto empty_root = m_tree.create_empty_root(m_sb.generation, alloc);
  if (!empty_root) {
    return std::unexpected(empty_root.error());
  }

  m_sb.main_root = *empty_root;

  auto empty_alloc = m_tree.create_empty_root(m_sb.generation, alloc);
  if (!empty_alloc) {
    return std::unexpected(empty_alloc.error());
  }

  m_sb.alloc_root = *empty_alloc;

  const std::uint64_t now = m_rt.now_ns();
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
  return m_dev.flush();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::mount() noexcept {
  auto spb = sectors_per_block();
  if (!spb) [[unlikely]] {
    return std::unexpected(spb.error());
  }

  m_total_blocks = m_dev.total_sectors() / *spb;
  if (m_total_blocks < MIN_VOLUME_BLOCKS) {
    return std::unexpected(FsError::CorruptSuperblock);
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
  m_tx_depth = 0;

  if (!init_wal_shards()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::array<SuperBlock, 3> candidates{};
  std::size_t cand_count = 0;
  for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
    if (!read_block_direct(slot_lba, page.span())) {
      continue;
    }

    SuperBlock cand{};
    std::memcpy(&cand, page.data(), sizeof(cand));
    if (!verify_superblock_checksum(cand)) {
      continue;
    }

    auto geom_ok = validate_superblock_geometry(cand);
    if (!geom_ok || !*geom_ok) {
      continue;
    }

    candidates[cand_count++] = cand;
  }

  if (cand_count == 0) {
    return std::unexpected(FsError::CorruptSuperblock);
  }

  std::sort(candidates.begin(), candidates.begin() + cand_count,
            [](const SuperBlock& a, const SuperBlock& b) noexcept {
              return a.generation > b.generation;
            });

  bool mounted_ok = false;
  FsError last_err = FsError::CorruptSuperblock;

  for (std::size_t i = 0; i < cand_count; ++i) {
    SuperBlock& cand = candidates[i];
    const auto incompat = static_cast<IncompatFlags>(cand.incompat_flags);
    if ((incompat & ~SUPPORTED_INCOMPAT_FLAGS) != IncompatFlags::None) {
      return std::unexpected(FsError::IncompatibleFeature);
    }

    m_block_cache.reset();
    m_sb = cand;
    m_read_only = (static_cast<RoCompatFlags>(cand.ro_compat_flags) & ~SUPPORTED_RO_COMPAT_FLAGS) !=
                  RoCompatFlags::None;
    m_reserved_blocks = compute_reserved_blocks(m_total_blocks, 4);

    auto root_ino = read_inode(ROOT_INODE_ID);
    if (!root_ino || !root_ino->is_dir()) {
      last_err = root_ino ? FsError::CorruptNode : root_ino.error();
      continue;
    }

    auto al = load_alloc_tree();
    if (!al) {
      last_err = al.error();
      continue;
    }

    auto rs = load_refcounts_and_snapshots();
    if (!rs) {
      last_err = rs.error();
      continue;
    }

    mounted_ok = true;
    break;
  }

  if (!mounted_ok) {
    return std::unexpected(last_err);
  }

  m_mounted = true;
  m_dirty = false;

  auto replayed = replay_wal_ring();
  if (!replayed) {
    m_mounted = false;
    return std::unexpected(replayed.error());
  }

  if (*replayed) {
    if (auto rs = load_refcounts_and_snapshots(); !rs) {
      m_mounted = false;
      return rs;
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

  if (*replayed || reclaimed > 0) {
    if (auto s = sync(); !s) {
      m_mounted = false;
      return s;
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::flush_wal_shard(std::uint32_t shard_id) noexcept {
  const std::uint32_t s = shard_id % m_active_wal_shards;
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

  const auto payload_src = ws.stage.buf.span().first(ws.stage.bytes);
  hdr.frame_checksum = compute_wal_frame_checksum(hdr, payload_src);
  std::memcpy(frame.data(), &hdr, sizeof(WalFrameHeader));
  if (ws.stage.bytes > 0) {
    std::memcpy(frame.data() + sizeof(WalFrameHeader), payload_src.data(), ws.stage.bytes);
  }

  const std::uint64_t target_lba = m_sb.wal_ring_start_lba + ws.start_slot + ws.write_cursor;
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

  const std::uint32_t target = shard_id % m_active_wal_shards;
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
  if (auto r = flush_refcounts_to_tree(next_gen); !r) {
    return r;
  }

  // Quarantine old alloc_root nodes as non-snapshot-shared so they recycle after SB FUA.
  if (!m_sb.alloc_root.empty()) {
    auto walked = m_tree.for_each_node(
        m_sb.alloc_root, [this](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
          return free_blocks(lba, 1, gen, /*committed_data=*/true, /*snapshot_aware=*/false);
        });
    if (!walked) {
      return walked;
    }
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

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  SuperBlock next_sb = m_sb;
  next_sb.generation = next_gen;
  next_sb.alloc_root = *new_alloc_root;
  next_sb.last_global_lsn = m_next_lsn;
  next_sb.wal_head_lsn = m_next_lsn;
  next_sb.free_block_count = bump_free_blocks() + post_sync_reusable.total_blocks();
  next_sb.sb_checksum = compute_superblock_checksum(next_sb);

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::memcpy(page.data(), &next_sb, sizeof(next_sb));

  const auto slots = superblock_slot_lbas(m_total_blocks);
  const std::uint64_t target_slot = slots[next_sb.generation % 3];
  if (auto r = write_block(target_slot, page.span(), true); !r) {
    return r;
  }

  if (auto r = m_dev.flush(); !r) {
    return r;
  }

  m_sb = next_sb;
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

  configure_wal_shards();
  m_dirty = false;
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
Result<void> Volume<Dev, Cache, Rt>::fsck() noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (!m_read_only) {
    if (auto r = m_block_cache.flush_dirty(); !r) {
      return r;
    }
  }

  auto r = m_tree.verify_tree(m_sb.main_root, /*bypass_cache=*/true);
  if (!r) {
    return r;
  }

  if (!m_sb.alloc_root.empty()) {
    if (r = m_tree.verify_tree(m_sb.alloc_root, /*bypass_cache=*/true); !r) {
      return r;
    }
  }

  if (!m_sb.snap_root.empty()) {
    if (r = m_tree.verify_tree(m_sb.snap_root, /*bypass_cache=*/true); !r) {
      return r;
    }

    const Key sn_lo = snapshot_key(0);
    const Key sn_hi = snapshot_key(std::numeric_limits<std::uint32_t>::max());
    FsError snap_err = FsError::Ok;
    r = m_tree.scan_range(
        m_sb.snap_root, sn_lo, sn_hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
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

          return true;
        });
    if (!r) {
      return r;
    }

    if (snap_err != FsError::Ok) {
      return std::unexpected(snap_err);
    }
  }

  auto root_ino = read_inode(ROOT_INODE_ID);
  if (!root_ino) {
    return std::unexpected(root_ino.error());
  }

  if (!root_ino->is_dir()) {
    return std::unexpected(FsError::CorruptNode);
  }

  FsError orphan_err = FsError::Ok;
  const Key lo = orphan_key(0);
  const Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());
  r = m_tree.scan_range(m_sb.main_root, lo, hi,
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

  if (orphan_err != FsError::Ok) {
    return std::unexpected(orphan_err);
  }

  return {};
}
}  // namespace orbis

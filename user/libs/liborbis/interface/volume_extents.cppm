export module erebus.orbis:volume_extents;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<typename Volume<Dev, Cache, Rt>::CoveringExtent>>
Volume<Dev, Cache, Rt>::find_covering_extent(std::uint64_t ino,
                                             std::uint64_t logical_off) noexcept {
  std::uint64_t scan_lo_off =
      logical_off >= MAX_EXTENT_BYTES ? (logical_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
  Key lo = extent_key(ino, scan_lo_off, 0);
  Key hi = extent_key(ino, logical_off, std::numeric_limits<std::uint16_t>::max());

  std::optional<CoveringExtent> best{};
  bool corrupt = false;
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key& k, std::span<const std::byte> raw) noexcept {
                               auto dec = decode_val(raw);
                               if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                 corrupt = true;
                                 return false;
                               }

                               ExtentPtr ext{};
                               std::memcpy(&ext, dec->second.data(), sizeof(ext));
                               if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                                   ext.logical_len > MAX_EXTENT_BYTES) {
                                 corrupt = true;
                                 return false;
                               }

                               std::uint64_t ext_start = k.offset_or_hash;
                               auto ext_end = ulib::maths::checked_add(ext_start, ext.logical_len);
                               if (!ext_end) {
                                 corrupt = true;
                                 return false;
                               }

                               if (ext_start <= logical_off && logical_off < *ext_end) {
                                 if (!best || ext.generation >= best->ptr.generation) {
                                   best = CoveringExtent{
                                       .key = k,
                                       .ptr = ext,
                                       .flags = dec->first.val_flags,
                                       .start_off = ext_start,
                                       .end_off = *ext_end,
                                   };
                                 }
                               }

                               return true;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (corrupt) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  return best;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint16_t> Volume<Dev, Cache, Rt>::next_extent_disambiguator(
    std::uint64_t ino, std::uint64_t blk_off) noexcept {
  Key lo = extent_key(ino, blk_off, 0);
  Key hi = extent_key(ino, blk_off, std::numeric_limits<std::uint16_t>::max());
  std::uint32_t candidate = 0;
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key& k, std::span<const std::byte>) noexcept {
                               if (k.disambiguator == candidate) {
                                 ++candidate;
                                 return true;
                               }

                               return false;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (candidate > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  return static_cast<std::uint16_t>(candidate);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_slice(
    const ExtentPtr& ext, std::uint64_t rel_blk_idx, std::size_t in_blk,
    std::span<std::byte> out) noexcept {
  std::uint32_t blocks = ext.physical_len / BLOCK_SIZE;
  if (blocks == 0 || blocks > MAX_EXTENT_BLOCKS || (ext.physical_len % BLOCK_SIZE) != 0 ||
      rel_blk_idx >= blocks || in_blk > BLOCK_SIZE || out.size() > BLOCK_SIZE - in_blk)
      [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (blocks == 1) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    if (ulib::crypto::Blake3::hash<16>(pinned->span()) != ext.checksum) [[unlikely]] {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    std::memcpy(out.data(), pinned->data() + in_blk, out.size());
    return {};
  }

  ulib::crypto::Blake3 hasher{};
  for (std::uint32_t b = 0; b < blocks; ++b) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba + b);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    hasher.update(pinned->span());
    if (b == rel_blk_idx) {
      std::memcpy(out.data(), pinned->data() + in_blk, out.size());
    }
  }

  Checksum128 digest{};
  hasher.finalize(digest);
  if (digest != ext.checksum) [[unlikely]] {
    std::memset(out.data(), 0, out.size());
    return std::unexpected(FsError::ChecksumMismatch);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_block(
    const ExtentPtr& ext, std::uint64_t rel_blk_idx, std::span<std::byte> out_block) noexcept {
  if (out_block.size() < BLOCK_SIZE) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_and_verify_extent_slice(ext, rel_blk_idx, 0, out_block.first(BLOCK_SIZE));
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::promote_inline_to_extent(std::uint64_t ino, InodeVal& inode,
                                                              std::uint64_t gen,
                                                              AllocClass cls) noexcept {
  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  page.zero();
  auto existing = get_main_record(inline_key(ino), page.span().first(MAX_INLINE_DATA_BYTES));
  if (!existing) {
    if (existing.error() == FsError::NotFound) {
      return {};
    }

    return std::unexpected(existing.error());
  }

  if (existing->second > inode.size) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  auto blk_lba = alloc_blocks(1, cls);
  if (!blk_lba) {
    return std::unexpected(blk_lba.error());
  }

  if (auto r = write_block(*blk_lba, page.span()); !r) {
    return r;
  }

  ExtentPtr ext{};
  ext.physical_len = BLOCK_SIZE;
  ext.physical_lba = *blk_lba;
  ext.logical_len = BLOCK_SIZE;
  ext.generation = m_sb.next_extent_gen++;
  ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

  if (auto r = put_main_record(extent_key(ino, 0, 0), std::as_bytes(std::span{&ext, 1}), gen, cls);
      !r) {
    return r;
  }

  if (auto r = erase_main_record(inline_key(ino), gen, cls); !r) {
    return r;
  }

  inode.blocks = 1;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_extents_in_range(std::uint64_t ino,
                                                            std::uint64_t range_start,
                                                            std::uint64_t range_end,
                                                            std::uint64_t gen,
                                                            AllocClass cls) noexcept {
  while (true) {
    std::optional<Key> to_erase{};
    ExtentPtr found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, range_start, 0);
    Key hi = extent_key(ino, range_end - 1, std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          if (k.offset_or_hash >= range_start && *ext_end <= range_end) {
            to_erase = k;
            found_flags = dec->first.val_flags;
            found_ext = ext;
            return false;
          }

          return true;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!to_erase) {
      return {};
    }

    if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
      return r;
    }

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
      if (auto r = free_extent_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                      found_ext.generation);
          !r) {
        return r;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_all_extents(std::uint64_t ino, std::uint64_t gen,
                                                       AllocClass cls) noexcept {
  while (true) {
    std::optional<Key> to_erase{};
    ExtentPtr found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, 0, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                      corrupt = true;
                                      return false;
                                    }

                                    to_erase = k;
                                    found_flags = dec->first.val_flags;
                                    std::memcpy(&found_ext, dec->second.data(), sizeof(found_ext));
                                    return false;
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!to_erase) {
      return {};
    }

    if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
      return r;
    }

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
      if (auto r = free_extent_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                      found_ext.generation);
          !r) {
        return r;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::compact_range(std::uint64_t ino, InodeVal& inode,
                                                   std::uint64_t range_start,
                                                   std::uint64_t range_end, std::uint64_t gen,
                                                   AllocClass cls) noexcept {
  if (range_start >= range_end || (range_start % BLOCK_SIZE) != 0 ||
      (range_end % BLOCK_SIZE) != 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::uint64_t range_bytes = range_end - range_start;
  std::uint32_t num_blks = static_cast<std::uint32_t>(range_bytes / BLOCK_SIZE);
  if (num_blks == 0 || num_blks > MAX_EXTENT_BLOCKS) {
    return std::unexpected(FsError::InvalidArgument);
  }

  AlignedPage<Cache> buf{m_cache, static_cast<std::size_t>(range_bytes)};
  if (!buf.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t newly_mapped = 0;
  for (std::uint32_t b = 0; b < num_blks; ++b) {
    std::uint64_t blk_off = range_start + static_cast<std::uint64_t>(b) * BLOCK_SIZE;
    auto dst = buf.span().subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (!*cov) {
      std::memset(dst.data(), 0, BLOCK_SIZE);
      ++newly_mapped;
      continue;
    }

    if (erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::memset(dst.data(), 0, BLOCK_SIZE);
      continue;
    }

    std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
    if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, dst); !r) {
      return r;
    }
  }

  auto new_lba = alloc_blocks(num_blks, cls);
  if (!new_lba) {
    return std::unexpected(new_lba.error());
  }

  if (auto r = write_blocks(*new_lba, num_blks, buf.span()); !r) {
    return r;
  }

  if (auto r = erase_extents_in_range(ino, range_start, range_end, gen, cls); !r) {
    return r;
  }

  auto disambig = next_extent_disambiguator(ino, range_start);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  ExtentPtr ext{};
  ext.physical_len = static_cast<std::uint32_t>(range_bytes);
  ext.physical_lba = *new_lba;
  ext.logical_len = range_bytes;
  ext.generation = m_sb.next_extent_gen++;
  ext.checksum = ulib::crypto::Blake3::hash<16>(buf.span());

  if (auto r = put_main_record(extent_key(ino, range_start, *disambig),
                               std::as_bytes(std::span{&ext, 1}), gen, cls);
      !r) {
    return r;
  }

  inode.blocks += newly_mapped;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::maybe_compact_base_extent(
    std::uint64_t ino, InodeVal& inode, std::uint64_t base_start, std::uint64_t base_end,
    const Key& base_key, std::uint64_t gen, AllocClass cls) noexcept {
  std::uint64_t base_blocks = (base_end - base_start) / BLOCK_SIZE;
  if (base_blocks <= 1) {
    return {};
  }

  std::uint64_t shadowed = 0;
  for (std::uint64_t blk_off = base_start; blk_off < base_end; blk_off += BLOCK_SIZE) {
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (*cov && !((*cov)->key == base_key)) {
      ++shadowed;
    }
  }

  if (shadowed * 4 > base_blocks) {
    return compact_range(ino, inode, base_start, base_end, gen, cls);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::extent_count(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::size_t count = 0;
  Key lo = extent_key(ino, 0, 0);
  Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max());
  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key&, std::span<const std::byte>) noexcept {
                               ++count;
                               return true;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  return count;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::compact_file(std::uint64_t ino) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return std::unexpected(m.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (inode->blocks == 0) {
    return 0;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::size_t compacted = 0;

  std::uint64_t cursor = 0;
  while (true) {
    std::optional<CoveringExtent> candidate{};
    bool corrupt = false;
    Key lo = extent_key(ino, cursor, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          candidate = CoveringExtent{k, ext, dec->first.val_flags, k.offset_or_hash, *ext_end};
          return false;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!candidate) {
      break;
    }

    bool has_overlap = false;
    Key ov_lo = extent_key(ino, candidate->start_off, 0);
    Key ov_hi = extent_key(ino, candidate->end_off - 1, std::numeric_limits<std::uint16_t>::max());
    scan = m_tree.scan_range(m_sb.main_root, ov_lo, ov_hi,
                             [&](const Key& k, std::span<const std::byte>) noexcept {
                               if (!(k == candidate->key)) {
                                 has_overlap = true;
                                 return false;
                               }

                               return true;
                             });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (has_overlap) {
      if (auto r = compact_range(ino, *inode, candidate->start_off, candidate->end_off, gen,
                                 AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      ++compacted;
    }

    cursor = candidate->end_off;
  }

  cursor = 0;
  while (true) {
    std::optional<std::uint64_t> run_start{};
    std::uint64_t run_end = 0;
    std::size_t run_count = 0;
    bool corrupt = false;

    Key lo = extent_key(ino, cursor, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
            if (!run_start) {
              cursor = *ext_end;
              return true;
            }

            return false;
          }

          if (!run_start) {
            run_start = k.offset_or_hash;
            run_end = *ext_end;
            run_count = 1;
            return true;
          }

          if (k.offset_or_hash == run_end && (*ext_end - *run_start) <= MAX_EXTENT_BYTES) {
            run_end = *ext_end;
            ++run_count;
            return true;
          }

          return false;
        });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!run_start) {
      break;
    }

    if (run_count >= 2) {
      if (auto r = compact_range(ino, *inode, *run_start, run_end, gen, AllocClass::User); !r) {
        return std::unexpected(r.error());
      }

      ++compacted;
    }

    cursor = run_end;
  }

  if (compacted > 0) {
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return std::unexpected(r.error());
    }
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return compacted;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::read(std::uint64_t ino, std::uint64_t offset,
                                                 std::span<std::byte> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (offset >= inode->size || out.empty()) {
    return 0;
  }

  std::size_t to_read = std::min<std::uint64_t>(out.size(), inode->size - offset);

  if (inode->blocks == 0) {
    std::array<std::byte, MAX_INLINE_DATA_BYTES> inline_buf{};
    auto res = get_main_record(inline_key(ino), inline_buf);
    if (!res) {
      if (res.error() == FsError::NotFound) {
        std::memset(out.data(), 0, to_read);
        return to_read;
      }

      return std::unexpected(res.error());
    }

    if (res->second > inode->size) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (offset < res->second) {
      std::size_t copy_len = std::min(to_read, res->second - static_cast<std::size_t>(offset));
      std::memcpy(out.data(), inline_buf.data() + offset, copy_len);
      if (copy_len < to_read) {
        std::memset(out.data() + copy_len, 0, to_read - copy_len);
      }
    } else {
      std::memset(out.data(), 0, to_read);
    }

    return to_read;
  }

  std::size_t done = 0;
  while (done < to_read) {
    std::uint64_t cur_off = offset + done;
    std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
    std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
    std::size_t chunk = std::min<std::size_t>(to_read - done, BLOCK_SIZE - in_blk);

    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (!*cov || erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::memset(out.data() + done, 0, chunk);
      done += chunk;
      continue;
    }

    std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
    if (auto r =
            read_and_verify_extent_slice((*cov)->ptr, rel_blk, in_blk, out.subspan(done, chunk));
        !r) {
      return std::unexpected(r.error());
    }

    done += chunk;
  }

  return to_read;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::write(std::uint64_t ino, std::uint64_t offset,
                                                  std::span<const std::byte> data) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return std::unexpected(m.error());
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (data.empty()) {
    return 0;
  }

  auto end_off = ulib::maths::checked_add(offset, std::uint64_t{data.size()});
  if (!end_off) {
    return std::unexpected(FsError::OutOfBounds);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t new_size = std::max(inode->size, *end_off);

  if (inode->blocks == 0 && new_size <= MAX_INLINE_DATA_BYTES) {
    std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
    auto existing = get_main_record(inline_key(ino), buf);
    if (!existing && existing.error() != FsError::NotFound) {
      return std::unexpected(existing.error());
    }

    if (existing && existing->second > inode->size) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    std::memcpy(buf.data() + offset, data.data(), data.size());

    if (auto r = put_main_record(inline_key(ino),
                                 std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                                 AllocClass::User);
        !r) {
      return std::unexpected(r.error());
    }

    inode->size = new_size;
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return data.size();
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  bool overwriting_all_blk0 = (offset == 0 && data.size() >= BLOCK_SIZE);
  if (inode->blocks == 0 && inode->size > 0) {
    if (overwriting_all_blk0) {
      if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::User);
          !r && r.error() != FsError::NotFound) {
        return std::unexpected(r.error());
      }
    } else if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return std::unexpected(r.error());
    }
  }

  std::size_t done = 0;
  while (done < data.size()) {
    std::uint64_t cur_off = offset + done;
    std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
    std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
    std::size_t remaining = data.size() - done;

    if (in_blk == 0 && remaining >= BLOCK_SIZE) {
      std::uint32_t run_blocks = std::min<std::size_t>(remaining / BLOCK_SIZE, MAX_EXTENT_BLOCKS);
      std::uint64_t run_bytes_total = static_cast<std::uint64_t>(run_blocks) * BLOCK_SIZE;
      std::uint64_t run_end = blk_off + run_bytes_total;

      bool can_batch = (run_blocks > 1);
      bool any_overlap = false;
      bool all_contained = true;
      if (can_batch) {
        std::uint64_t scan_lo =
            blk_off >= MAX_EXTENT_BYTES ? (blk_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
        Key lo = extent_key(ino, scan_lo, 0);
        Key hi = extent_key(ino, run_end - 1, std::numeric_limits<std::uint16_t>::max());
        bool corrupt = false;
        auto scan = m_tree.scan_range(
            m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
              auto dec = decode_val(raw);
              if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                corrupt = true;
                return false;
              }

              ExtentPtr ext{};
              std::memcpy(&ext, dec->second.data(), sizeof(ext));
              if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                  ext.logical_len > MAX_EXTENT_BYTES) {
                corrupt = true;
                return false;
              }

              auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
              if (!ext_end) {
                corrupt = true;
                return false;
              }

              if (k.offset_or_hash < run_end && *ext_end > blk_off) {
                any_overlap = true;
                if (k.offset_or_hash < blk_off || *ext_end > run_end) {
                  all_contained = false;
                  return false;
                }
              }

              return true;
            });
        if (!scan) {
          return std::unexpected(scan.error());
        }

        if (corrupt) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        can_batch = (!any_overlap || all_contained);
      }

      std::uint32_t write_blks = can_batch ? run_blocks : 1;
      std::size_t write_bytes = static_cast<std::size_t>(write_blks) * BLOCK_SIZE;
      auto chunk_span = data.subspan(done, write_bytes);

      auto new_lba = alloc_blocks(write_blks, AllocClass::User);
      if (!new_lba) {
        return std::unexpected(new_lba.error());
      }

      if (auto r = write_blocks(*new_lba, write_blks, chunk_span); !r) {
        return std::unexpected(r.error());
      }

      ExtentPtr ext{};
      ext.physical_len = static_cast<std::uint32_t>(write_bytes);
      ext.physical_lba = *new_lba;
      ext.logical_len = write_bytes;
      ext.generation = m_sb.next_extent_gen++;
      ext.checksum = ulib::crypto::Blake3::hash<16>(chunk_span);

      if (write_blks > 1) {
        std::uint64_t newly_mapped = write_blks;
        if (any_overlap) {
          newly_mapped = 0;
          for (std::uint32_t b = 0; b < write_blks; ++b) {
            auto cov =
                find_covering_extent(ino, blk_off + static_cast<std::uint64_t>(b) * BLOCK_SIZE);
            if (!cov) {
              return std::unexpected(cov.error());
            }

            if (!*cov) {
              ++newly_mapped;
            }
          }

          if (auto r = erase_extents_in_range(ino, blk_off, run_end, gen, AllocClass::User); !r) {
            return std::unexpected(r.error());
          }
        }

        if (auto r = put_main_record(extent_key(ino, blk_off, 0), std::as_bytes(std::span{&ext, 1}),
                                     gen, AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }

        inode->blocks += newly_mapped;
      } else {
        auto cov = find_covering_extent(ino, blk_off);
        if (!cov) {
          return std::unexpected(cov.error());
        }

        if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
          if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                       AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }

          if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
            if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation);
                !r) {
              return std::unexpected(r.error());
            }
          }
        } else {
          auto disambig = next_extent_disambiguator(ino, blk_off);
          if (!disambig) {
            return std::unexpected(disambig.error());
          }

          if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                       std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }

          if (!*cov) {
            inode->blocks += 1;
          } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
            if (auto r = maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                                   (*cov)->key, gen, AllocClass::User);
                !r) {
              return std::unexpected(r.error());
            }
          }
        }
      }

      done += write_bytes;
      continue;
    }

    std::size_t chunk = std::min<std::size_t>(remaining, BLOCK_SIZE - in_blk);
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    page.zero();
    if (*cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
      if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
        return std::unexpected(r.error());
      }
    }

    std::memcpy(page.data() + in_blk, data.data() + done, chunk);
    auto new_lba = alloc_blocks(1, AllocClass::User);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto r = write_block(*new_lba, page.span()); !r) {
      return std::unexpected(r.error());
    }

    ExtentPtr ext{};
    ext.physical_len = BLOCK_SIZE;
    ext.physical_lba = *new_lba;
    ext.logical_len = BLOCK_SIZE;
    ext.generation = m_sb.next_extent_gen++;
    ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

    if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
      if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                   AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
        if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation); !r) {
          return std::unexpected(r.error());
        }
      }
    } else {
      auto disambig = next_extent_disambiguator(ino, blk_off);
      if (!disambig) {
        return std::unexpected(disambig.error());
      }

      if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                   std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      if (!*cov) {
        inode->blocks += 1;
      } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
        if (auto r = maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                               (*cov)->key, gen, AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }
      }
    }

    done += chunk;
  }

  inode->size = new_size;
  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return data.size();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::fallocate(std::uint64_t ino, std::uint64_t offset,
                                               std::uint64_t len) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (len == 0) {
    return {};
  }

  auto end_off = ulib::maths::checked_add(offset, len);
  if (!end_off) {
    return std::unexpected(FsError::OutOfBounds);
  }

  auto aligned_end = ulib::maths::align_up_checked(*end_off, BLOCK_SIZE);
  if (!aligned_end) {
    return std::unexpected(FsError::OutOfBounds);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (inode->blocks == 0 && inode->size > 0) {
    if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return r;
    }
  }

  std::uint64_t cur = ulib::maths::align_down(offset, BLOCK_SIZE);
  while (cur < *aligned_end) {
    auto cov = find_covering_extent(ino, cur);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (*cov) {
      cur = (*cov)->end_off;
      continue;
    }

    std::uint64_t rem_blks = (*aligned_end - cur) / BLOCK_SIZE;
    std::uint32_t run_blks =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(rem_blks, MAX_EXTENT_BLOCKS));

    ExtentPtr ext{};
    ext.physical_len = 0;
    ext.physical_lba = 0;
    ext.logical_len = static_cast<std::uint64_t>(run_blks) * BLOCK_SIZE;
    ext.generation = m_sb.next_extent_gen++;

    if (auto r = put_main_record(extent_key(ino, cur, 0), std::as_bytes(std::span{&ext, 1}), gen,
                                 AllocClass::User, ValFlags::Unwritten);
        !r) {
      return r;
    }

    inode->blocks += run_blks;
    cur += ext.logical_len;
  }

  if (*end_off > inode->size) {
    inode->size = *end_off;
  }

  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate(std::uint64_t ino, std::uint64_t new_size) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  if (inode->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (new_size == inode->size) {
    return {};
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;

  if (new_size == 0) {
    if (inode->blocks == 0) {
      if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::Reclaim);
          !r && r.error() != FsError::NotFound) {
        return r;
      }
    } else {
      if (auto r = erase_all_extents(ino, gen, AllocClass::Reclaim); !r) {
        return r;
      }

      inode->blocks = 0;
    }
  } else if (new_size < inode->size) {
    if (inode->blocks == 0) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
      auto res = get_main_record(inline_key(ino), buf);
      if (!res && res.error() != FsError::NotFound) {
        return std::unexpected(res.error());
      }

      if (res && res->second > new_size) {
        if (auto r = put_main_record(inline_key(ino),
                                     std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                                     AllocClass::Reclaim);
            !r) {
          return r;
        }
      }
    } else {
      auto keep_end = ulib::maths::align_up_checked(new_size, BLOCK_SIZE);
      if (!keep_end) {
        return std::unexpected(FsError::OutOfBounds);
      }

      std::size_t tail_off = static_cast<std::size_t>(new_size % BLOCK_SIZE);
      bool tail_zeroed_via_straddle = false;

      if (*keep_end > 0) {
        while (true) {
          std::uint64_t scan_lo =
              *keep_end >= MAX_EXTENT_BYTES ? (*keep_end - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
          Key lo = extent_key(ino, scan_lo, 0);
          Key hi = extent_key(ino, *keep_end - 1, std::numeric_limits<std::uint16_t>::max());

          std::optional<Key> straddle_key{};
          ExtentPtr straddle_ext{};
          ValFlags straddle_flags{ValFlags::None};
          bool corrupt = false;
          auto scan = m_tree.scan_range(
              m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
                auto dec = decode_val(raw);
                if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                  corrupt = true;
                  return false;
                }

                ExtentPtr ext{};
                std::memcpy(&ext, dec->second.data(), sizeof(ext));
                if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                    ext.logical_len > MAX_EXTENT_BYTES) {
                  corrupt = true;
                  return false;
                }

                auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
                if (!ext_end) {
                  corrupt = true;
                  return false;
                }

                if (k.offset_or_hash < *keep_end && *ext_end > *keep_end) {
                  straddle_key = k;
                  straddle_ext = ext;
                  straddle_flags = dec->first.val_flags;
                  return false;
                }

                return true;
              });
          if (!scan) {
            return std::unexpected(scan.error());
          }

          if (corrupt) [[unlikely]] {
            return std::unexpected(FsError::CorruptNode);
          }

          if (!straddle_key) {
            break;
          }

          std::uint64_t kept_bytes = *keep_end - straddle_key->offset_or_hash;
          std::uint32_t kept_blks = static_cast<std::uint32_t>(kept_bytes / BLOCK_SIZE);
          std::uint64_t old_blks = straddle_ext.logical_len / BLOCK_SIZE;

          if (erebus::has_flag(straddle_flags, ValFlags::Unwritten)) {
            straddle_ext.logical_len = kept_bytes;
            straddle_ext.generation = m_sb.next_extent_gen++;
            if (auto r = put_main_record(*straddle_key, std::as_bytes(std::span{&straddle_ext, 1}),
                                         gen, AllocClass::Reclaim, straddle_flags);
                !r) {
              return r;
            }
          } else {
            std::uint32_t phys_blks = straddle_ext.physical_len / BLOCK_SIZE;
            if (phys_blks == 0 || phys_blks > MAX_EXTENT_BLOCKS ||
                (straddle_ext.physical_len % BLOCK_SIZE) != 0 || kept_blks > phys_blks) {
              return std::unexpected(FsError::CorruptNode);
            }

            AlignedPage<Cache> ext_buf{m_cache, straddle_ext.physical_len};
            if (!ext_buf.valid()) {
              return std::unexpected(FsError::OutOfMemory);
            }

            if (auto r = read_blocks(straddle_ext.physical_lba, phys_blks, ext_buf.span()); !r) {
              return r;
            }

            if (ulib::crypto::Blake3::hash<16>(ext_buf.span()) != straddle_ext.checksum)
                [[unlikely]] {
              return std::unexpected(FsError::ChecksumMismatch);
            }

            if (tail_off != 0) {
              std::size_t zero_from = new_size - straddle_key->offset_or_hash;
              if (zero_from < kept_bytes) {
                std::memset(ext_buf.data() + zero_from, 0,
                            static_cast<std::size_t>(kept_bytes) - zero_from);
                tail_zeroed_via_straddle = true;
              }
            }

            auto new_lba = alloc_blocks(kept_blks, AllocClass::Reclaim);
            if (!new_lba) {
              return std::unexpected(new_lba.error());
            }

            auto kept_span = ext_buf.span().first(static_cast<std::size_t>(kept_bytes));
            if (auto r = write_blocks(*new_lba, kept_blks, kept_span); !r) {
              return r;
            }

            ExtentPtr trimmed{};
            trimmed.physical_len = static_cast<std::uint32_t>(kept_bytes);
            trimmed.physical_lba = *new_lba;
            trimmed.logical_len = kept_bytes;
            trimmed.generation = m_sb.next_extent_gen++;
            trimmed.checksum = ulib::crypto::Blake3::hash<16>(kept_span);

            if (auto r = put_main_record(*straddle_key, std::as_bytes(std::span{&trimmed, 1}), gen,
                                         AllocClass::Reclaim);
                !r) {
              return r;
            }

            if (auto r = free_extent_blocks(straddle_ext.physical_lba, phys_blks,
                                            straddle_ext.generation);
                !r) {
              return r;
            }
          }

          std::uint64_t dropped_blks = old_blks > kept_blks ? (old_blks - kept_blks) : 0;
          inode->blocks = inode->blocks > dropped_blks ? (inode->blocks - dropped_blks) : 0;
        }
      }

      if (tail_off != 0) {
        std::uint64_t tail_blk = ulib::maths::align_down(new_size, BLOCK_SIZE);
        auto cov = find_covering_extent(ino, tail_blk);
        if (!cov) {
          return std::unexpected(cov.error());
        }

        bool need_zero = *cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten) &&
                         (!tail_zeroed_via_straddle || (*cov)->ptr.logical_len == BLOCK_SIZE);
        if (need_zero) {
          AlignedPage<Cache> page{m_cache};
          if (!page.valid()) {
            return std::unexpected(FsError::OutOfMemory);
          }

          std::uint64_t rel_blk = (tail_blk - (*cov)->start_off) / BLOCK_SIZE;
          if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
            return r;
          }

          std::memset(page.data() + tail_off, 0, BLOCK_SIZE - tail_off);
          auto new_lba = alloc_blocks(1, AllocClass::Reclaim);
          if (!new_lba) {
            return std::unexpected(new_lba.error());
          }

          if (auto r = write_block(*new_lba, page.span()); !r) {
            return r;
          }

          ExtentPtr ext{};
          ext.physical_len = BLOCK_SIZE;
          ext.physical_lba = *new_lba;
          ext.logical_len = BLOCK_SIZE;
          ext.generation = m_sb.next_extent_gen++;
          ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

          if ((*cov)->start_off == tail_blk && (*cov)->ptr.logical_len == BLOCK_SIZE) {
            if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                         AllocClass::Reclaim);
                !r) {
              return r;
            }

            if (auto r = free_extent_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation);
                !r) {
              return r;
            }
          } else {
            auto disambig = next_extent_disambiguator(ino, tail_blk);
            if (!disambig) {
              return std::unexpected(disambig.error());
            }

            if (auto r =
                    put_main_record(extent_key(ino, tail_blk, *disambig),
                                    std::as_bytes(std::span{&ext, 1}), gen, AllocClass::Reclaim);
                !r) {
              return r;
            }
          }
        }
      }

      while (true) {
        std::optional<Key> to_erase{};
        ExtentPtr ext{};
        ValFlags flags{ValFlags::None};
        bool corrupt = false;
        auto scan = m_tree.scan_range(m_sb.main_root, extent_key(ino, *keep_end, 0),
                                      extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                                 std::numeric_limits<std::uint16_t>::max()),
                                      [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                        auto dec = decode_val(raw);
                                        if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                          corrupt = true;
                                          return false;
                                        }

                                        to_erase = k;
                                        flags = dec->first.val_flags;
                                        std::memcpy(&ext, dec->second.data(), sizeof(ext));
                                        return false;
                                      });
        if (!scan) {
          return std::unexpected(scan.error());
        }

        if (corrupt) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        if (!to_erase) {
          break;
        }

        if (auto r = erase_main_record(*to_erase, gen, AllocClass::Reclaim); !r) {
          return r;
        }

        if (!erebus::has_flag(flags, ValFlags::Unwritten) && ext.physical_len > 0) {
          std::uint64_t blks = ext.physical_len / BLOCK_SIZE;
          if (auto r = free_extent_blocks(ext.physical_lba, blks, ext.generation); !r) {
            return r;
          }

          inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
        } else {
          std::uint64_t blks = ext.logical_len / BLOCK_SIZE;
          inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
        }
      }
    }
  } else if (inode->blocks == 0 && new_size > MAX_INLINE_DATA_BYTES && inode->size > 0) {
    if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return r;
    }
  }

  bool is_shrink = new_size < inode->size;
  inode->size = new_size;
  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen, is_shrink ? AllocClass::Reclaim : AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}
}  // namespace orbis

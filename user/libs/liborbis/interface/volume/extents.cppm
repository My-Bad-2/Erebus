export module erebus.orbis:volume_extents;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::optional<typename Volume<Dev, Cache, Rt>::ValidatedExtent>
Volume<Dev, Cache, Rt>::decode_validated_extent(std::span<const std::byte> raw,
                                                std::uint64_t start_off) noexcept {
  auto dec = decode_val(raw);
  auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
  if (!dec || !de) {
    return std::nullopt;
  }

  const ExtentPtr& ext = de->ext;
  if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
      ext.logical_len > MAX_EXTENT_BYTES) {
    return std::nullopt;
  }

  auto end_off = ulib::maths::checked_add(start_off, ext.logical_len);
  if (!end_off) {
    return std::nullopt;
  }

  return ValidatedExtent{*de, dec->first.val_flags, *end_off};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::commit_single_block_extent(
    std::uint64_t ino, InodeVal& inode, std::uint64_t blk_off,
    const std::optional<CoveringExtent>& cov, const DecodedExtent& de, ValFlags ext_flags,
    std::uint64_t gen, AllocClass cls) noexcept {
  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto enc_bytes = encode_extent_payload(de, enc_buf);
  if (cov && cov->start_off == blk_off && cov->decoded.ext.logical_len == BLOCK_SIZE) {
    if (auto r = put_main_record(cov->key, enc_bytes, gen, cls, ext_flags); !r) {
      return r;
    }

    if (!erebus::has_flag(cov->flags, ValFlags::Unwritten) && cov->decoded.ext.physical_len > 0) {
      return quota_free_extent(inode.uid, cov->decoded, gen);
    }

    return {};
  }

  auto disambig = next_extent_disambiguator(ino, blk_off);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  if (auto r = put_main_record(extent_key(ino, blk_off, *disambig), enc_bytes, gen, cls, ext_flags);
      !r) {
    return r;
  }

  if (!cov) {
    inode.blocks += 1;
    return {};
  }

  if (cov->decoded.ext.logical_len > BLOCK_SIZE) {
    return maybe_compact_base_extent(ino, inode, cov->start_off, cov->end_off, cov->key, gen, cls);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::write_inline_small(std::uint64_t ino, InodeVal& inode,
                                                               std::uint64_t offset,
                                                               std::span<const std::byte> data,
                                                               std::uint64_t new_size,
                                                               std::uint64_t gen) noexcept {
  std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
  auto existing = get_main_record(inline_key(ino), buf);
  if (!existing && existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  if (existing && existing->second > inode.size) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  std::memcpy(buf.data() + offset, data.data(), data.size());
  if (quotas_enabled() && new_size > inode.size) {
    auto delta = static_cast<std::int64_t>(new_size - inode.size);
    if (auto q = quota_check_and_bill_bytes(inode.uid, delta, 0, gen, AllocClass::User); !q) {
      return std::unexpected(q.error());
    }
  }

  if (auto r = put_main_record(inline_key(ino),
                               std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                               AllocClass::User);
      !r) {
    return std::unexpected(r.error());
  }

  return data.size();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::prepare_write_from_inline(std::uint64_t ino, InodeVal& inode,
                                                               std::uint64_t offset,
                                                               std::size_t data_len,
                                                               std::uint64_t gen) noexcept {
  if (inode.blocks != 0 || inode.size == 0) {
    return {};
  }

  bool overwriting_all_blk0 = (offset == 0 && data_len >= BLOCK_SIZE);
  if (!overwriting_all_blk0) {
    return promote_inline_to_extent(ino, inode, gen, AllocClass::User);
  }

  if (quotas_enabled()) {
    auto delta = -static_cast<std::int64_t>(inode.size);
    if (auto q = quota_check_and_bill_bytes(inode.uid, delta, 0, gen, AllocClass::Reclaim); !q) {
      return q;
    }
  }

  auto r = erase_main_record(inline_key(ino), gen, AllocClass::User);
  return (r || r.error() == FsError::NotFound) ? Result<void>{} : r;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::pair<bool, bool>> Volume<Dev, Cache, Rt>::check_batch_write_overlap(
    std::uint64_t ino, std::uint64_t blk_off, std::uint64_t run_end) noexcept {
  bool any_overlap = false;
  bool all_contained = true;
  bool corrupt = false;
  std::uint64_t scan_lo =
      blk_off >= MAX_EXTENT_BYTES ? (blk_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;

  auto scan =
      m_tree.scan_range(m_sb.main_root, extent_key(ino, scan_lo, 0),
                        extent_key(ino, run_end - 1, std::numeric_limits<std::uint16_t>::max()),
                        [&](const Key& k, std::span<const std::byte> raw) noexcept {
                          auto ve = decode_validated_extent(raw, k.offset_or_hash);
                          if (!ve) {
                            corrupt = true;
                            return false;
                          }

                          if (k.offset_or_hash < run_end && ve->end_off > blk_off) {
                            any_overlap = true;
                            if (k.offset_or_hash < blk_off || ve->end_off > run_end) {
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

  return std::pair{any_overlap, !any_overlap || all_contained};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::write_aligned_run(
    std::uint64_t ino, InodeVal& inode, std::uint64_t blk_off,
    std::span<const std::byte> remaining_data, std::uint64_t gen) noexcept {
  std::uint32_t run_blocks =
      std::min<std::size_t>(remaining_data.size() / BLOCK_SIZE, MAX_EXTENT_BLOCKS);
  std::uint64_t run_end = blk_off + static_cast<std::uint64_t>(run_blocks) * BLOCK_SIZE;

  bool any_overlap = false;
  bool can_batch = false;
  if (run_blocks > 1) {
    auto ov = check_batch_write_overlap(ino, blk_off, run_end);
    if (!ov) {
      return std::unexpected(ov.error());
    }

    any_overlap = ov->first;
    can_batch = ov->second;
  }

  std::uint32_t write_blks = can_batch ? run_blocks : 1;
  std::size_t write_bytes = static_cast<std::size_t>(write_blks) * BLOCK_SIZE;
  auto written =
      write_transformed_extent(ino, blk_off, remaining_data.first(write_bytes), AllocClass::User);
  if (!written) {
    return std::unexpected(written.error());
  }

  auto [de, ext_flags] = *written;
  if (write_blks == 1) {
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (auto r = commit_single_block_extent(ino, inode, blk_off, *cov, de, ext_flags, gen,
                                            AllocClass::User);
        !r) {
      return std::unexpected(r.error());
    }

    return write_bytes;
  }

  std::uint64_t newly_mapped = write_blks;
  if (any_overlap) {
    newly_mapped = 0;
    for (std::uint32_t b = 0; b < write_blks; ++b) {
      auto cov = find_covering_extent(ino, blk_off + static_cast<std::uint64_t>(b) * BLOCK_SIZE);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      newly_mapped += (*cov ? 0u : 1u);
    }

    if (auto r = erase_extents_in_range(ino, blk_off, run_end, gen, AllocClass::User); !r) {
      return std::unexpected(r.error());
    }
  }

  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto enc_bytes = encode_extent_payload(de, enc_buf);
  if (auto r =
          put_main_record(extent_key(ino, blk_off, 0), enc_bytes, gen, AllocClass::User, ext_flags);
      !r) {
    return std::unexpected(r.error());
  }

  inode.blocks += newly_mapped;
  return write_bytes;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::write_partial_block(
    std::uint64_t ino, InodeVal& inode, std::uint64_t blk_off, std::size_t in_blk,
    std::span<const std::byte> chunk_data, AlignedPage<Cache>& page, std::uint64_t gen) noexcept {
  if (!page.valid()) {
    page = AlignedPage<Cache>{m_cache};
    if (!page.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }
  }

  auto cov = find_covering_extent(ino, blk_off);
  if (!cov) {
    return std::unexpected(cov.error());
  }

  page.zero();
  if (*cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
    std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
    if (auto r = read_and_verify_extent_block(ino, (*cov)->start_off, (*cov)->decoded,
                                              (*cov)->flags, rel_blk, page.span());
        !r) {
      if (is_encrypted()) {
        ulib::crypto::secure_zero(page.span());
      }

      return std::unexpected(r.error());
    }
  }

  std::memcpy(page.data() + in_blk, chunk_data.data(), chunk_data.size());
  auto written = write_transformed_extent(ino, blk_off, page.span(), AllocClass::User);
  if (is_encrypted()) {
    ulib::crypto::secure_zero(page.span());
  }

  if (!written) {
    return std::unexpected(written.error());
  }

  auto [de, ext_flags] = *written;
  if (auto r = commit_single_block_extent(ino, inode, blk_off, *cov, de, ext_flags, gen,
                                          AllocClass::User);
      !r) {
    return std::unexpected(r.error());
  }

  return chunk_data.size();
}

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
                               auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
                               if (!dec || !de) {
                                 corrupt = true;
                                 return false;
                               }

                               const ExtentPtr& ext = de->ext;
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
                                 if (!best || ext.generation >= best->decoded.ext.generation) {
                                   best = CoveringExtent{
                                       .key = k,
                                       .decoded = *de,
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

  if (quotas_enabled() && existing->second > 0) {
    if (auto q = quota_check_and_bill_bytes(inode.uid, -static_cast<std::int64_t>(existing->second),
                                            0, gen, AllocClass::Reclaim);
        !q) {
      return q;
    }
  }

  auto written = write_transformed_extent(ino, 0, page.span(), cls);
  if (!written) {
    return std::unexpected(written.error());
  }

  auto [de, ext_flags] = *written;
  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto enc_bytes = encode_extent_payload(de, enc_buf);
  if (auto r = put_main_record(extent_key(ino, 0, 0), enc_bytes, gen, cls, ext_flags); !r) {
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
  std::uint32_t owner_uid = 0;
  bool track_quota = quotas_enabled();
  if (track_quota) {
    if (auto iv = read_inode(ino); iv) {
      owner_uid = iv->uid;
    }
  }

  while (true) {
    std::optional<Key> to_erase{};
    DecodedExtent found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, range_start, 0);
    Key hi = extent_key(ino, range_end - 1, std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            corrupt = true;
            return false;
          }

          const ExtentPtr& ext = de->ext;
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
            found_ext = *de;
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

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.ext.physical_len > 0) {
      if (auto r = quota_free_extent(owner_uid, found_ext, gen); !r) {
        return r;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_all_extents(std::uint64_t ino, std::uint64_t gen,
                                                       AllocClass cls) noexcept {
  std::uint32_t owner_uid = 0;
  bool track_quota = quotas_enabled();
  if (track_quota) {
    if (auto iv = read_inode(ino); iv) {
      owner_uid = iv->uid;
    }
  }

  while (true) {
    std::optional<Key> to_erase{};
    DecodedExtent found_ext{};
    ValFlags found_flags{ValFlags::None};
    bool corrupt = false;

    Key lo = extent_key(ino, 0, 0);
    Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    auto scan = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            corrupt = true;
            return false;
          }

          to_erase = k;
          found_flags = dec->first.val_flags;
          found_ext = *de;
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

    if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.ext.physical_len > 0) {
      if (auto r = quota_free_extent(owner_uid, found_ext, gen); !r) {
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

  bool enc_vol = is_encrypted();
  std::uint64_t newly_mapped = 0;
  for (std::uint32_t b = 0; b < num_blks; ++b) {
    std::uint64_t blk_off = range_start + static_cast<std::uint64_t>(b) * BLOCK_SIZE;
    auto dst = buf.span().subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      if (enc_vol) {
        ulib::crypto::secure_zero(buf.span());
      }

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
    if (auto r = read_and_verify_extent_block(ino, (*cov)->start_off, (*cov)->decoded,
                                              (*cov)->flags, rel_blk, dst);
        !r) {
      if (enc_vol) {
        ulib::crypto::secure_zero(buf.span());
      }

      return r;
    }
  }

  auto written = write_transformed_extent(ino, range_start, buf.span(), cls, AllocStream::Cold);
  if (enc_vol) {
    ulib::crypto::secure_zero(buf.span());
  }

  if (!written) {
    return std::unexpected(written.error());
  }

  auto [de, ext_flags] = *written;
  if (auto r = erase_extents_in_range(ino, range_start, range_end, gen, cls); !r) {
    return r;
  }

  auto disambig = next_extent_disambiguator(ino, range_start);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto enc_bytes = encode_extent_payload(de, enc_buf);
  if (auto r =
          put_main_record(extent_key(ino, range_start, *disambig), enc_bytes, gen, cls, ext_flags);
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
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
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            corrupt = true;
            return false;
          }

          const ExtentPtr& ext = de->ext;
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

          candidate = CoveringExtent{k, *de, dec->first.val_flags, k.offset_or_hash, *ext_end};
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
          auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
          if (!dec || !de) {
            corrupt = true;
            return false;
          }

          const ExtentPtr& ext = de->ext;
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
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

    auto cov = find_covering_extent(ino, blk_off);
    if (!cov) {
      return std::unexpected(cov.error());
    }

    if (!*cov || erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
      std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
      std::size_t chunk = std::min<std::size_t>(to_read - done, BLOCK_SIZE - in_blk);
      std::memset(out.data() + done, 0, chunk);
      done += chunk;
      continue;
    }

    std::uint64_t run_end = std::min<std::uint64_t>(offset + to_read, (*cov)->end_off);
    if (run_end > blk_off + BLOCK_SIZE) {
      // Stop before the earliest newer shadow extent overlapping [cur_off, run_end).
      bool corrupt = false;
      auto scan =
          m_tree.scan_range(m_sb.main_root, extent_key(ino, blk_off + 1, 0),
                            extent_key(ino, run_end - 1, std::numeric_limits<std::uint16_t>::max()),
                            [&](const Key& k, std::span<const std::byte> raw) noexcept {
                              auto dec = decode_val(raw);
                              auto de = dec ? decode_extent_payload(dec->second) : std::nullopt;
                              if (!dec || !de) {
                                corrupt = true;
                                return false;
                              }

                              const ExtentPtr& ext = de->ext;
                              if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                                  ext.logical_len > MAX_EXTENT_BYTES) {
                                corrupt = true;
                                return false;
                              }

                              if (ext.generation >= (*cov)->decoded.ext.generation) {
                                run_end = k.offset_or_hash;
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
    }

    std::size_t chunk = static_cast<std::size_t>(run_end - cur_off);
    if (auto r =
            read_and_verify_extent_range(ino, (*cov)->start_off, (*cov)->decoded, (*cov)->flags,
                                         cur_off - (*cov)->start_off, out.subspan(done, chunk));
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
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

  // Small-file inline fast path (skipped on encrypted volumes so plaintext never hits B+tree
  // leaves).
  if (!is_encrypted() && inode->blocks == 0 && new_size <= MAX_INLINE_DATA_BYTES) {
    auto r = write_inline_small(ino, *inode, offset, data, new_size, gen);
    if (!r) {
      return std::unexpected(r.error());
    }
  } else {
    if (auto p = prepare_write_from_inline(ino, *inode, offset, data.size(), gen); !p) {
      return std::unexpected(p.error());
    }

    AlignedPage<Cache> page{};
    std::size_t done = 0;
    while (done < data.size()) {
      std::uint64_t cur_off = offset + done;
      std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
      std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
      std::span<const std::byte> rem = data.subspan(done);

      auto step =
          (in_blk == 0 && rem.size() >= BLOCK_SIZE)
              ? write_aligned_run(ino, *inode, blk_off, rem, gen)
              : write_partial_block(
                    ino, *inode, blk_off, in_blk,
                    rem.first(std::min<std::size_t>(rem.size(), BLOCK_SIZE - in_blk)), page, gen);
      if (!step) {
        return std::unexpected(step.error());
      }

      done += *step;
    }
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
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
Result<void> Volume<Dev, Cache, Rt>::truncate_to_zero(std::uint64_t ino, InodeVal& inode,
                                                      std::uint64_t gen) noexcept {
  if (inode.blocks != 0) {
    if (auto r = erase_all_extents(ino, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    inode.blocks = 0;
    return {};
  }

  if (quotas_enabled() && inode.size > 0) {
    auto delta = -static_cast<std::int64_t>(inode.size);
    if (auto q = quota_check_and_bill_bytes(inode.uid, delta, 0, gen, AllocClass::Reclaim); !q) {
      return q;
    }
  }

  auto r = erase_main_record(inline_key(ino), gen, AllocClass::Reclaim);
  return (r || r.error() == FsError::NotFound) ? Result<void>{} : r;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate_shrink_inline(std::uint64_t ino,
                                                            const InodeVal& inode,
                                                            std::uint64_t new_size,
                                                            std::uint64_t gen) noexcept {
  std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
  auto res = get_main_record(inline_key(ino), buf);
  if (!res && res.error() != FsError::NotFound) {
    return std::unexpected(res.error());
  }

  if (quotas_enabled()) {
    auto delta = -static_cast<std::int64_t>(inode.size - new_size);
    if (auto q = quota_check_and_bill_bytes(inode.uid, delta, 0, gen, AllocClass::Reclaim); !q) {
      return q;
    }
  }

  if (res && res->second > new_size) {
    return put_main_record(inline_key(ino),
                           std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                           AllocClass::Reclaim);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<std::pair<Key, typename Volume<Dev, Cache, Rt>::ValidatedExtent>>>
Volume<Dev, Cache, Rt>::find_straddling_extent(std::uint64_t ino, std::uint64_t keep_end) noexcept {
  std::uint64_t scan_lo =
      keep_end >= MAX_EXTENT_BYTES ? (keep_end - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
  Key lo = extent_key(ino, scan_lo, 0);
  Key hi = extent_key(ino, keep_end - 1, std::numeric_limits<std::uint16_t>::max());

  std::optional<std::pair<Key, ValidatedExtent>> found{};
  bool corrupt = false;
  auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                  auto ve = decode_validated_extent(raw, k.offset_or_hash);
                                  if (!ve) {
                                    corrupt = true;
                                    return false;
                                  }

                                  if (k.offset_or_hash < keep_end && ve->end_off > keep_end) {
                                    found = std::pair{k, *ve};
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

  return found;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::trim_straddling_extent(
    std::uint64_t ino, InodeVal& inode, const Key& key, ValidatedExtent& straddle,
    std::uint64_t keep_end, std::uint64_t new_size, std::size_t tail_off,
    bool& tail_zeroed_via_straddle, std::uint64_t gen) noexcept {
  ExtentPtr& straddle_ext = straddle.de.ext;
  std::uint64_t kept_bytes = keep_end - key.offset_or_hash;
  std::uint32_t kept_blks = static_cast<std::uint32_t>(kept_bytes / BLOCK_SIZE);
  std::uint64_t old_blks = straddle_ext.logical_len / BLOCK_SIZE;

  if (erebus::has_flag(straddle.flags, ValFlags::Unwritten)) {
    straddle_ext.logical_len = kept_bytes;
    straddle_ext.generation = m_sb.next_extent_gen++;
    std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
    auto enc_bytes = encode_extent_payload(straddle.de, enc_buf);
    if (auto r = put_main_record(key, enc_bytes, gen, AllocClass::Reclaim, straddle.flags); !r) {
      return r;
    }

    std::uint64_t dropped_blks = old_blks > kept_blks ? (old_blks - kept_blks) : 0;
    inode.blocks = inode.blocks > dropped_blks ? (inode.blocks - dropped_blks) : 0;
    return {};
  }

  std::uint32_t phys_blks = straddle_ext.physical_len / BLOCK_SIZE;
  if (phys_blks == 0 || phys_blks > MAX_EXTENT_BLOCKS ||
      (straddle_ext.physical_len % BLOCK_SIZE) != 0 || kept_blks == 0 || kept_blks > old_blks)
      [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  AlignedPage<Cache> kept_buf{m_cache, static_cast<std::size_t>(kept_bytes)};
  if (!kept_buf.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto kept_span = kept_buf.span().first(static_cast<std::size_t>(kept_bytes));
  if (auto r = read_and_verify_extent_range(ino, key.offset_or_hash, straddle.de, straddle.flags, 0,
                                            kept_span);
      !r) {
    if (is_encrypted()) {
      ulib::crypto::secure_zero(kept_buf.span());
    }

    return r;
  }

  if (tail_off != 0) {
    std::size_t zero_from = static_cast<std::size_t>(new_size - key.offset_or_hash);
    if (zero_from < kept_bytes) {
      std::memset(kept_buf.data() + zero_from, 0, static_cast<std::size_t>(kept_bytes) - zero_from);
      tail_zeroed_via_straddle = true;
    }
  }

  auto written = write_transformed_extent(ino, key.offset_or_hash, kept_span, AllocClass::Reclaim);
  if (is_encrypted()) {
    ulib::crypto::secure_zero(kept_buf.span());
  }

  if (!written) {
    return std::unexpected(written.error());
  }

  auto [trimmed, trimmed_flags] = *written;
  std::array<std::byte, MAX_EXTENT_RECORD_BYTES> enc_buf{};
  auto enc_bytes = encode_extent_payload(trimmed, enc_buf);
  if (auto r = put_main_record(key, enc_bytes, gen, AllocClass::Reclaim, trimmed_flags); !r) {
    return r;
  }

  if (auto r = quota_free_extent(inode.uid, straddle.de, gen); !r) {
    return r;
  }

  std::uint64_t dropped_blks = old_blks > kept_blks ? (old_blks - kept_blks) : 0;
  inode.blocks = inode.blocks > dropped_blks ? (inode.blocks - dropped_blks) : 0;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate_trim_straddling_extents(
    std::uint64_t ino, InodeVal& inode, std::uint64_t keep_end, std::uint64_t new_size,
    std::size_t tail_off, bool& tail_zeroed_via_straddle, std::uint64_t gen) noexcept {
  if (keep_end == 0) {
    return {};
  }

  while (true) {
    auto found = find_straddling_extent(ino, keep_end);
    if (!found) {
      return std::unexpected(found.error());
    }

    if (!*found) {
      return {};
    }

    if (auto r = trim_straddling_extent(ino, inode, (*found)->first, (*found)->second, keep_end,
                                        new_size, tail_off, tail_zeroed_via_straddle, gen);
        !r) {
      return r;
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate_zero_tail_block(std::uint64_t ino, InodeVal& inode,
                                                              std::uint64_t new_size,
                                                              std::size_t tail_off,
                                                              bool tail_zeroed_via_straddle,
                                                              std::uint64_t gen) noexcept {
  if (tail_off == 0) {
    return {};
  }

  std::uint64_t tail_blk = ulib::maths::align_down(new_size, BLOCK_SIZE);
  auto cov = find_covering_extent(ino, tail_blk);
  if (!cov) {
    return std::unexpected(cov.error());
  }

  bool need_zero = *cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten) &&
                   (!tail_zeroed_via_straddle || (*cov)->decoded.ext.logical_len == BLOCK_SIZE);
  if (!need_zero) {
    return {};
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t rel_blk = (tail_blk - (*cov)->start_off) / BLOCK_SIZE;
  if (auto r = read_and_verify_extent_block(ino, (*cov)->start_off, (*cov)->decoded, (*cov)->flags,
                                            rel_blk, page.span());
      !r) {
    if (is_encrypted()) {
      ulib::crypto::secure_zero(page.span());
    }

    return r;
  }

  std::memset(page.data() + tail_off, 0, BLOCK_SIZE - tail_off);
  auto written = write_transformed_extent(ino, tail_blk, page.span(), AllocClass::Reclaim);
  if (is_encrypted()) {
    ulib::crypto::secure_zero(page.span());
  }

  if (!written) {
    return std::unexpected(written.error());
  }

  auto [de, ext_flags] = *written;
  // Preserve historical truncate behavior: never increment inode.blocks on an overlapping overlay.
  std::uint64_t saved_blocks = inode.blocks;
  auto r = commit_single_block_extent(ino, inode, tail_blk, *cov, de, ext_flags, gen,
                                      AllocClass::Reclaim);
  inode.blocks = saved_blocks;
  return r;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::truncate_erase_tail_extents(std::uint64_t ino, InodeVal& inode,
                                                                 std::uint64_t keep_end,
                                                                 std::uint64_t gen) noexcept {
  while (true) {
    std::optional<Key> to_erase{};
    DecodedExtent de{};
    ValFlags flags{ValFlags::None};
    bool corrupt = false;
    auto scan = m_tree.scan_range(m_sb.main_root, extent_key(ino, keep_end, 0),
                                  extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                             std::numeric_limits<std::uint16_t>::max()),
                                  [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    auto d =
                                        dec ? decode_extent_payload(dec->second) : std::nullopt;
                                    if (!dec || !d) {
                                      corrupt = true;
                                      return false;
                                    }

                                    to_erase = k;
                                    flags = dec->first.val_flags;
                                    de = *d;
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

    if (auto r = erase_main_record(*to_erase, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (!erebus::has_flag(flags, ValFlags::Unwritten) && de.ext.physical_len > 0) {
      if (auto r = quota_free_extent(inode.uid, de, gen); !r) {
        return r;
      }
    }

    std::uint64_t log_blks = de.ext.logical_len / BLOCK_SIZE;
    inode.blocks = inode.blocks > log_blks ? (inode.blocks - log_blks) : 0;
  }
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

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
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
  bool is_shrink = new_size < inode->size;

  if (new_size == 0) {
    if (auto r = truncate_to_zero(ino, *inode, gen); !r) {
      return r;
    }
  } else if (is_shrink && inode->blocks == 0) {
    if (auto r = truncate_shrink_inline(ino, *inode, new_size, gen); !r) {
      return r;
    }
  } else if (is_shrink) {
    auto keep_end = ulib::maths::align_up_checked(new_size, BLOCK_SIZE);
    if (!keep_end) {
      return std::unexpected(FsError::OutOfBounds);
    }

    std::size_t tail_off = static_cast<std::size_t>(new_size % BLOCK_SIZE);
    bool tail_zeroed_via_straddle = false;
    if (auto r = truncate_trim_straddling_extents(ino, *inode, *keep_end, new_size, tail_off,
                                                  tail_zeroed_via_straddle, gen);
        !r) {
      return r;
    }

    if (auto r = truncate_zero_tail_block(ino, *inode, new_size, tail_off, tail_zeroed_via_straddle,
                                          gen);
        !r) {
      return r;
    }

    if (auto r = truncate_erase_tail_extents(ino, *inode, *keep_end, gen); !r) {
      return r;
    }
  } else if (inode->blocks == 0 && new_size > MAX_INLINE_DATA_BYTES && inode->size > 0) {
    if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
      return r;
    }
  } else if (inode->blocks == 0 && new_size <= MAX_INLINE_DATA_BYTES && quotas_enabled()) {
    auto delta = static_cast<std::int64_t>(new_size - inode->size);
    if (auto q = quota_check_and_bill_bytes(inode->uid, delta, 0, gen, AllocClass::User); !q) {
      return q;
    }
  }

  inode->size = new_size;
  inode->mtime_ns = m_rt.now_ns();
  inode->ctime_ns = inode->mtime_ns;
  if (auto r = write_inode(*inode, gen, is_shrink ? AllocClass::Reclaim : AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

}  // namespace orbis

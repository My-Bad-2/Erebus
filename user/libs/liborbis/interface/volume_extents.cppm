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

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::array<std::byte, 28> Volume<Dev, Cache, Rt>::build_smk_wrap_aad(
    std::uint32_t version, std::uint32_t key_epoch, std::uint32_t kek_epoch) const noexcept {
  std::array<std::byte, 28> aad{};
  std::memcpy(aad.data(), m_sb.uuid.data(), m_sb.uuid.size());
  auto view = std::span{aad};
  ulib::endian::store_le32(view.subspan(16).first<4>(), version);
  ulib::endian::store_le32(view.subspan(20).first<4>(), key_epoch);
  ulib::endian::store_le32(view.subspan(24).first<4>(), kek_epoch);
  return aad;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
VolumeKey Volume<Dev, Cache, Rt>::derive_inode_key(std::uint64_t ino) const noexcept {
  // Bind SMK, volume UUID, inode ID, and key epoch for strict cross-volume/epoch domain separation.
  std::array<std::byte,
             VOLUME_KEY_BYTES + sizeof(Uuid) + sizeof(std::uint64_t) + sizeof(std::uint32_t)>
      mat{};
  std::memcpy(mat.data(), m_smk.data(), m_smk.size());
  std::memcpy(mat.data() + VOLUME_KEY_BYTES, m_sb.uuid.data(), m_sb.uuid.size());
  auto view = std::span{mat};
  ulib::endian::store_le64(view.subspan(VOLUME_KEY_BYTES + sizeof(Uuid)).first<8>(), ino);
  ulib::endian::store_le32(view.subspan(VOLUME_KEY_BYTES + sizeof(Uuid) + 8).first<4>(),
                           m_sb.crypto.key_epoch);

  VolumeKey key =
      ulib::crypto::Blake3::hash_derive_key<VOLUME_KEY_BYTES>("orbis v1 inode-key", mat);
  ulib::crypto::secure_zero(mat);
  return key;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
ulib::crypto::xchacha20_poly1305::Nonce Volume<Dev, Cache, Rt>::derive_extent_nonce(
    std::uint64_t ino, std::uint64_t logical_offset, std::uint64_t ext_gen) const noexcept {
  // physical_lba is intentionally excluded so zero-knowledge GC/evacuation can relocate extents.
  std::array<std::byte, sizeof(Uuid) + 3 * sizeof(std::uint64_t)> mat{};
  std::memcpy(mat.data(), m_sb.uuid.data(), m_sb.uuid.size());
  auto view = std::span{mat};
  ulib::endian::store_le64(view.subspan(16).first<8>(), ino);
  ulib::endian::store_le64(view.subspan(24).first<8>(), logical_offset);
  ulib::endian::store_le64(view.subspan(32).first<8>(), ext_gen);

  return ulib::crypto::Blake3::hash_derive_key<ulib::crypto::xchacha20_poly1305::NONCE_BYTES>(
      "orbis v1 extent-nonce", mat);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::array<std::byte, 58> Volume<Dev, Cache, Rt>::build_extent_aad(std::uint64_t ino,
                                                                   std::uint64_t logical_offset,
                                                                   const ExtentPtr& ext,
                                                                   ValFlags flags) const noexcept {
  std::array<std::byte, 58> aad{};
  std::memcpy(aad.data(), m_sb.uuid.data(), m_sb.uuid.size());
  auto view = std::span{aad};
  ulib::endian::store_le64(view.subspan(16).first<8>(), ino);
  ulib::endian::store_le64(view.subspan(24).first<8>(), logical_offset);
  ulib::endian::store_le64(view.subspan(32).first<8>(), ext.generation);
  ulib::endian::store_le64(view.subspan(40).first<8>(), ext.logical_len);
  ulib::endian::store_le32(view.subspan(48).first<4>(), ext.physical_len);
  ulib::endian::store_le32(view.subspan(52).first<4>(), m_sb.crypto.key_epoch);
  aad[56] = static_cast<std::byte>(ext.codec_and_crypto);
  aad[57] = static_cast<std::byte>(flags);
  return aad;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>>
Volume<Dev, Cache, Rt>::try_compress_extent_lz4(std::span<const std::byte> plaintext,
                                                bool encrypt) noexcept {
  if (!lz4::passes_incompressibility_gate(plaintext)) {
    return std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>{};
  }

  AlignedPage<Cache> comp_buf{m_cache, plaintext.size()};
  if (!comp_buf.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  comp_buf.zero();
  std::uint32_t logical_blocks = static_cast<std::uint32_t>(plaintext.size() / BLOCK_SIZE);
  std::uint32_t chunk_count =
      static_cast<std::uint32_t>((plaintext.size() + lz4::CHUNK_BYTES - 1) / lz4::CHUNK_BYTES);
  std::size_t table_bytes = sizeof(lz4::CompressedExtentHeader) +
                            static_cast<std::size_t>(chunk_count + 1) * sizeof(std::uint32_t);
  std::size_t cursor = table_bytes;
  bool comp_ok = (table_bytes < plaintext.size());

  for (std::uint32_t c = 0; comp_ok && c < chunk_count; ++c) {
    std::size_t src_off = static_cast<std::size_t>(c) * lz4::CHUNK_BYTES;
    std::size_t src_len = std::min(lz4::CHUNK_BYTES, plaintext.size() - src_off);
    auto src_chunk = plaintext.subspan(src_off, src_len);

    if (cursor >= plaintext.size()) {
      comp_ok = false;
      break;
    }

    std::size_t avail = plaintext.size() - cursor;
    auto written = lz4::compress_block(src_chunk, comp_buf.span().subspan(cursor, avail));
    std::uint32_t start_entry = static_cast<std::uint32_t>(cursor);

    if (written && *written > 0 && *written < src_len) {
      cursor += *written;
    } else if (src_len <= avail) {
      std::memcpy(comp_buf.data() + cursor, src_chunk.data(), src_len);
      start_entry |= lz4::CHUNK_RAW_FLAG;
      cursor += src_len;
    } else {
      comp_ok = false;
      break;
    }

    ulib::endian::store_le32(comp_buf.span()
                                 .subspan(sizeof(lz4::CompressedExtentHeader) +
                                          static_cast<std::size_t>(c) * sizeof(std::uint32_t))
                                 .template first<4>(),
                             start_entry);
  }

  if (comp_ok) {
    ulib::endian::store_le32(
        comp_buf.span()
            .subspan(sizeof(lz4::CompressedExtentHeader) +
                     static_cast<std::size_t>(chunk_count) * sizeof(std::uint32_t))
            .template first<4>(),
        static_cast<std::uint32_t>(cursor));

    std::size_t padded_bytes = ulib::maths::align_up(cursor, static_cast<std::size_t>(BLOCK_SIZE));
    std::uint32_t comp_blocks = static_cast<std::uint32_t>(padded_bytes / BLOCK_SIZE);
    if (comp_blocks > 0 && comp_blocks < logical_blocks) {
      lz4::CompressedExtentHeader hdr{};
      hdr.magic = lz4::COMP_MAGIC;
      hdr.chunk_size = lz4::CHUNK_BYTES;
      hdr.chunk_count = chunk_count;
      std::memcpy(comp_buf.data(), &hdr, sizeof(hdr));
      if (encrypt && padded_bytes < comp_buf.size()) {
        ulib::crypto::secure_zero(comp_buf.span().subspan(padded_bytes));
      }

      return std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>{
          std::pair{std::move(comp_buf), comp_blocks}};
    }
  }

  if (encrypt) {
    ulib::crypto::secure_zero(comp_buf.span());
  }

  return std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>{};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::uint8_t Volume<Dev, Cache, Rt>::select_cross_device_peers(
    RedundancyProfile red, std::uint16_t primary_dev,
    std::array<std::uint16_t, MAX_EXTENT_REPLICAS>& peer_devs,
    std::uint8_t& peer_count) const noexcept {
  std::uint8_t extra_needed = 0;
  if (red == RedundancyProfile::Mirror2 || red == RedundancyProfile::EcRs) {
    extra_needed = 1;
  } else if (red == RedundancyProfile::Mirror3) {
    extra_needed = 2;
  }

  peer_count = 0;
  if (extra_needed == 0) {
    return 0;
  }

  m_devices.range(0, std::numeric_limits<std::uint16_t>::max(),
                  [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                    if (id == primary_dev || desc.state != DeviceState::Online) {
                      return true;
                    }

                    peer_devs[peer_count++] = id;
                    return peer_count < extra_needed;
                  });
  return extra_needed;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::write_extent_stripes(const DecodedExtent& de,
                                                          bool cross_device, bool encrypt,
                                                          std::uint32_t phys_blocks,
                                                          std::span<const std::byte> phys_ro,
                                                          AllocStream stream) noexcept {
  const ExtentPtr& ext = de.ext;
  if (auto wr =
          write_blocks_on(ext.device_id, ext.physical_lba, phys_blocks, phys_ro, false, stream);
      !wr) {
    return wr;
  }

  RedundancyProfile red = extent_redundancy(ext);
  if (red == RedundancyProfile::Mirror2 || red == RedundancyProfile::Mirror3) {
    std::uint32_t copies = (red == RedundancyProfile::Mirror3) ? 3u : 2u;
    for (std::uint32_t c = 1; c < copies; ++c) {
      std::uint16_t target_dev = cross_device ? de.replicas[c - 1].device_id : ext.device_id;
      std::uint64_t target_lba =
          cross_device ? de.replicas[c - 1].physical_lba
                       : (ext.physical_lba + static_cast<std::uint64_t>(c) * phys_blocks);
      if (auto wr = write_blocks_on(target_dev, target_lba, phys_blocks, phys_ro, false, stream);
          !wr) {
        return wr;
      }
    }

    return {};
  }

  if (red != RedundancyProfile::EcRs) {
    return {};
  }

  AlignedPage<Cache> parity_buf{m_cache, BLOCK_SIZE};
  if (!parity_buf.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  parity_buf.zero();
  auto parity_span = parity_buf.span().first(BLOCK_SIZE);
  for (std::uint32_t b = 0; b < phys_blocks; ++b) {
    auto blk = phys_ro.subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
    xor_block_inplace(parity_span.template first<BLOCK_SIZE>(), blk.template first<BLOCK_SIZE>());
  }

  std::uint16_t parity_dev = cross_device ? de.replicas[0].device_id : ext.device_id;
  std::uint64_t parity_lba =
      cross_device ? de.replicas[0].physical_lba : (ext.physical_lba + phys_blocks);
  auto wr = write_blocks_on(parity_dev, parity_lba, 1, parity_span, false, stream);
  if (encrypt) {
    ulib::crypto::secure_zero(parity_buf.span());
  }

  return wr;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::pair<DecodedExtent, ValFlags>> Volume<Dev, Cache, Rt>::write_transformed_extent(
    std::uint64_t ino, std::uint64_t logical_offset, std::span<const std::byte> plaintext,
    AllocClass cls, std::optional<AllocStream> stream_override) noexcept {
  if (plaintext.empty() || (plaintext.size() % BLOCK_SIZE) != 0 ||
      plaintext.size() > MAX_EXTENT_BYTES) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  bool encrypt = (m_sb.default_enc_algo != EncAlgo::None);
  if (encrypt) {
    if (!is_encrypted_enc_algo(m_sb.default_enc_algo)) [[unlikely]] {
      return std::unexpected(FsError::Unsupported);
    }

    if (!m_unlocked) [[unlikely]] {
      return std::unexpected(FsError::Locked);
    }
  }

  auto pol = read_storage_policy(ino);
  if (!pol) {
    return std::unexpected(pol.error());
  }

  std::uint32_t logical_blocks = static_cast<std::uint32_t>(plaintext.size() / BLOCK_SIZE);
  bool strict_conf =
      erebus::has_flag(m_sb.crypto.policy_flags, VolumePolicyFlags::StrictConfidential) ||
      (*pol && erebus::has_flag((*pol)->mask, PolicyFieldMask::StrictConfidential) &&
       (*pol)->strict_confidential != 0);

  CompressionCodec desired_codec = m_sb.crypto.default_compression;
  if (*pol) {
    if (erebus::has_flag((*pol)->mask, PolicyFieldMask::Compression)) {
      desired_codec = (*pol)->compression;
    } else if (erebus::has_flag((*pol)->mask, PolicyFieldMask::Profile) &&
               (*pol)->profile == WorkloadProfile::ArchiveImmutable) {
      desired_codec = CompressionCodec::Lz4;
    }
  }

  AlignedPage<Cache> staged{};
  std::span<const std::byte> phys_ro = plaintext;
  std::span<std::byte> phys_rw{};
  std::uint32_t phys_blocks = logical_blocks;
  CompressionCodec used_codec = CompressionCodec::None;
  ValFlags val_flags = ValFlags::None;

  auto wipe_staged = [&]() noexcept {
    if (encrypt && staged.valid()) {
      ulib::crypto::secure_zero(staged.span());
    }
  };

  bool try_compress = (desired_codec == CompressionCodec::Lz4) && !(encrypt && strict_conf) &&
                      (logical_blocks >= 2);
  if (try_compress) {
    auto comp = try_compress_extent_lz4(plaintext, encrypt);
    if (!comp) {
      return std::unexpected(comp.error());
    }

    if (*comp) {
      staged = std::move((*comp)->first);
      phys_blocks = (*comp)->second;
      phys_rw = staged.span().first(phys_blocks * BLOCK_SIZE);
      phys_ro = phys_rw;
      used_codec = CompressionCodec::Lz4;
      val_flags = val_flags | ValFlags::Compressed;
    }
  }

  std::uint32_t phys_bytes = phys_blocks * BLOCK_SIZE;
  if (quotas_enabled()) {
    auto ino_v = read_inode(ino);
    if (!ino_v) {
      wipe_staged();
      return std::unexpected(ino_v.error());
    }

    if (auto q = quota_check_and_bill_bytes(ino_v->uid, static_cast<std::int64_t>(phys_bytes), 0,
                                            m_sb.generation + 1, cls);
        !q) {
      wipe_staged();
      return std::unexpected(q.error());
    }
  }

  DeviceTier tier = (*pol && erebus::has_flag((*pol)->mask, PolicyFieldMask::Tier))
                        ? (*pol)->target_tier
                        : DeviceTier::NvmeFast;
  RedundancyProfile red = (*pol && erebus::has_flag((*pol)->mask, PolicyFieldMask::Redundancy))
                              ? (*pol)->redundancy
                              : RedundancyProfile::Single;
  std::uint16_t dev_id = select_device_for_tier(tier);
  std::uint32_t stored_blocks = redundancy_physical_blocks(phys_blocks, red);

  std::array<std::uint16_t, MAX_EXTENT_REPLICAS> peer_devs{};
  std::uint8_t peer_count = 0;
  std::uint8_t extra_needed = select_cross_device_peers(red, dev_id, peer_devs, peer_count);
  bool cross_device = (extra_needed > 0 && peer_count == extra_needed);
  std::uint32_t primary_blocks = cross_device ? phys_blocks : stored_blocks;

  AllocStream stream = stream_override.value_or(
      classify_write_stream(ino, logical_offset, logical_blocks, /*is_compaction=*/false, *pol));
  bool use_small_slab = (dev_id == 0) && (red == RedundancyProfile::Single) &&
                        (cls == AllocClass::User) && (stream == AllocStream::Hot) &&
                        (logical_offset == 0) && (primary_blocks <= SMALL_FILE_MAX_BLOCKS);

  auto new_lba = (dev_id != 0) ? alloc_blocks_on(dev_id, primary_blocks, cls, stream)
                               : (use_small_slab ? alloc_small_file_blocks(ino, primary_blocks, cls)
                                                 : alloc_blocks(primary_blocks, cls, stream));
  if (!new_lba) {
    wipe_staged();
    return std::unexpected(new_lba.error());
  }

  DecodedExtent de{};
  if (cross_device) {
    std::uint32_t replica_blocks = (red == RedundancyProfile::EcRs) ? 1u : phys_blocks;
    for (std::uint8_t i = 0; i < extra_needed; ++i) {
      auto peer_lba = alloc_blocks_on(peer_devs[i], replica_blocks, cls, stream);
      if (!peer_lba) {
        wipe_staged();
        return std::unexpected(peer_lba.error());
      }

      de.replicas[i] = StripeReplica{peer_devs[i], 0, 0, *peer_lba};
    }

    de.replica_count = extra_needed;
  }

  if (encrypt) {
    val_flags = val_flags | ValFlags::Encrypted;
  }

  ExtentPtr& ext = de.ext;
  ext.device_id = dev_id;
  ext.tier_and_profile = pack_tier_and_profile(tier, red);
  ext.physical_len = phys_bytes;
  ext.physical_lba = *new_lba;
  ext.logical_len = plaintext.size();
  ext.generation = m_sb.next_extent_gen++;
  ext.codec_and_crypto =
      pack_codec_and_crypto(used_codec, encrypt ? m_sb.default_enc_algo : EncAlgo::None);

  if (encrypt) {
    if (!staged.valid()) {
      staged = AlignedPage<Cache>{m_cache, ext.physical_len};
      if (!staged.valid()) [[unlikely]] {
        return std::unexpected(FsError::OutOfMemory);
      }

      std::memcpy(staged.data(), plaintext.data(), plaintext.size());
      phys_rw = staged.span().first(ext.physical_len);
    }

    VolumeKey inode_key = derive_inode_key(ino);
    auto nonce = derive_extent_nonce(ino, logical_offset, ext.generation);
    auto aad = build_extent_aad(ino, logical_offset, ext, val_flags);
    bool sealed =
        aead_seal_in_place(m_sb.default_enc_algo, inode_key, nonce, aad, phys_rw, ext.checksum);
    ulib::crypto::secure_zero(inode_key);
    if (!sealed) [[unlikely]] {
      wipe_staged();
      return std::unexpected(FsError::Unsupported);
    }

    phys_ro = phys_rw;
  } else {
    ext.checksum = ulib::crypto::Blake3::hash<16>(phys_ro);
  }

  auto wr = write_extent_stripes(de, cross_device, encrypt, phys_blocks, phys_ro, stream);
  wipe_staged();
  if (!wr) {
    return std::unexpected(wr.error());
  }

  return std::pair{de, val_flags};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::read_extent_fast_path_dev0(std::uint64_t ino,
                                                                const ExtentPtr& ext,
                                                                std::uint32_t phys_blocks,
                                                                std::uint64_t byte_off_in_ext,
                                                                std::span<std::byte> out) noexcept {
  if (ext.physical_len != ext.logical_len) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  RedundancyProfile red = extent_redundancy(ext);
  if (phys_blocks == 1) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba, ino);
    if (pinned && ulib::crypto::Blake3::hash<16>(pinned->span()) == ext.checksum) {
      std::memcpy(out.data(), pinned->data() + static_cast<std::size_t>(byte_off_in_ext),
                  out.size());
      return true;
    }

    if (red == RedundancyProfile::Single) {
      return std::unexpected(pinned ? FsError::ChecksumMismatch : pinned.error());
    }

    return false;
  }

  std::uint64_t range_end = byte_off_in_ext + out.size();
  ulib::crypto::Blake3 hasher{};
  FsError fast_err = FsError::Ok;
  for (std::uint32_t b = 0; b < phys_blocks; ++b) {
    auto pinned = m_block_cache.get_or_read(ext.physical_lba + b, ino);
    if (!pinned) {
      fast_err = pinned.error();
      break;
    }

    hasher.update(pinned->span());
    std::uint64_t blk_start = static_cast<std::uint64_t>(b) * BLOCK_SIZE;
    std::uint64_t blk_end = blk_start + BLOCK_SIZE;
    if (blk_end > byte_off_in_ext && blk_start < range_end) {
      std::uint64_t copy_start = std::max(blk_start, byte_off_in_ext);
      std::uint64_t copy_end = std::min(blk_end, range_end);
      std::memcpy(out.data() + static_cast<std::size_t>(copy_start - byte_off_in_ext),
                  pinned->data() + static_cast<std::size_t>(copy_start - blk_start),
                  static_cast<std::size_t>(copy_end - copy_start));
    }
  }

  if (fast_err == FsError::Ok) {
    Checksum128 digest{};
    hasher.finalize(digest);
    if (digest == ext.checksum) {
      return true;
    }

    fast_err = FsError::ChecksumMismatch;
  }

  std::memset(out.data(), 0, out.size());
  if (red == RedundancyProfile::Single) {
    return std::unexpected(fast_err);
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::decompress_extent_range_lz4(const ExtentPtr& ext,
                                                                 std::span<std::byte> phys_span,
                                                                 std::uint64_t byte_off_in_ext,
                                                                 std::span<std::byte> out,
                                                                 bool is_enc) noexcept {
  auto fail = [&](FsError err) noexcept -> Result<void> {
    if (is_enc) {
      ulib::crypto::secure_zero(phys_span);
    }

    return std::unexpected(err);
  };

  if (phys_span.size() < sizeof(lz4::CompressedExtentHeader)) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  lz4::CompressedExtentHeader hdr{};
  std::memcpy(&hdr, phys_span.data(), sizeof(hdr));
  if (hdr.magic != lz4::COMP_MAGIC || hdr.chunk_size == 0 || hdr.chunk_size > lz4::CHUNK_BYTES ||
      hdr.chunk_count == 0) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  std::uint64_t expected_chunks = (ext.logical_len + hdr.chunk_size - 1) / hdr.chunk_size;
  std::size_t table_bytes = sizeof(lz4::CompressedExtentHeader) +
                            static_cast<std::size_t>(hdr.chunk_count + 1) * sizeof(std::uint32_t);
  if (hdr.chunk_count != expected_chunks || table_bytes > phys_span.size()) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  std::size_t req_start = static_cast<std::size_t>(byte_off_in_ext);
  std::size_t req_end = req_start + out.size();
  std::uint32_t first_chunk = static_cast<std::uint32_t>(req_start / hdr.chunk_size);
  std::uint32_t last_chunk = static_cast<std::uint32_t>((req_end - 1) / hdr.chunk_size);
  if (last_chunk >= hdr.chunk_count) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  AlignedPage<Cache> dec_buf{};
  auto wipe_all = [&]() noexcept {
    if (!is_enc) {
      return;
    }

    if (dec_buf.valid()) {
      ulib::crypto::secure_zero(dec_buf.span());
    }

    ulib::crypto::secure_zero(phys_span);
  };

  for (std::uint32_t c = first_chunk; c <= last_chunk; ++c) {
    std::size_t off_pos =
        sizeof(lz4::CompressedExtentHeader) + static_cast<std::size_t>(c) * sizeof(std::uint32_t);
    std::uint32_t entry_start =
        ulib::endian::load_le32(phys_span.subspan(off_pos).template first<4>());
    std::uint32_t entry_end = ulib::endian::load_le32(
        phys_span.subspan(off_pos + sizeof(std::uint32_t)).template first<4>());

    bool is_raw = (entry_start & lz4::CHUNK_RAW_FLAG) != 0;
    std::size_t chunk_start = entry_start & ~lz4::CHUNK_RAW_FLAG;
    std::size_t chunk_end = entry_end & ~lz4::CHUNK_RAW_FLAG;
    if (chunk_start < table_bytes || chunk_end <= chunk_start || chunk_end > phys_span.size())
        [[unlikely]] {
      wipe_all();
      return std::unexpected(FsError::CorruptNode);
    }

    std::size_t chunk_log_off = static_cast<std::size_t>(c) * hdr.chunk_size;
    std::size_t expected_chunk_len = std::min<std::size_t>(
        hdr.chunk_size, static_cast<std::size_t>(ext.logical_len) - chunk_log_off);
    std::size_t stored_len = chunk_end - chunk_start;
    auto chunk_src = phys_span.subspan(chunk_start, stored_len);

    std::size_t copy_start = std::max(req_start, chunk_log_off);
    std::size_t copy_end = std::min(req_end, chunk_log_off + expected_chunk_len);
    std::size_t in_chunk = copy_start - chunk_log_off;
    std::size_t copy_len = copy_end - copy_start;
    std::byte* dst = out.data() + (copy_start - req_start);

    if (is_raw) {
      if (stored_len != expected_chunk_len) [[unlikely]] {
        wipe_all();
        return std::unexpected(FsError::CorruptNode);
      }

      std::memcpy(dst, chunk_src.data() + in_chunk, copy_len);
      continue;
    }

    if (!dec_buf.valid()) {
      dec_buf = AlignedPage<Cache>{m_cache, hdr.chunk_size};
      if (!dec_buf.valid()) [[unlikely]] {
        wipe_all();
        return std::unexpected(FsError::OutOfMemory);
      }
    }

    auto decoded = lz4::decompress_block(chunk_src, dec_buf.span().first(expected_chunk_len));
    if (!decoded || *decoded != expected_chunk_len) [[unlikely]] {
      wipe_all();
      return std::unexpected(FsError::CorruptNode);
    }

    std::memcpy(dst, dec_buf.data() + in_chunk, copy_len);
  }

  wipe_all();
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_range(
    std::uint64_t ino, std::uint64_t ext_start_off, const DecodedExtent& de, ValFlags flags,
    std::uint64_t byte_off_in_ext, std::span<std::byte> out) noexcept {
  const ExtentPtr& ext = de.ext;
  std::uint32_t phys_blocks = ext.physical_len / BLOCK_SIZE;
  std::uint64_t log_blocks = ext.logical_len / BLOCK_SIZE;
  if (phys_blocks == 0 || phys_blocks > MAX_EXTENT_BLOCKS || (ext.physical_len % BLOCK_SIZE) != 0 ||
      log_blocks == 0 || log_blocks > MAX_EXTENT_BLOCKS || (ext.logical_len % BLOCK_SIZE) != 0 ||
      byte_off_in_ext > ext.logical_len || out.size() > ext.logical_len - byte_off_in_ext)
      [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (out.empty()) {
    return {};
  }

  CompressionCodec codec = extent_compression(ext);
  EncAlgo enc = extent_encryption(ext);
  bool is_comp = erebus::has_flag(flags, ValFlags::Compressed);
  bool is_enc = erebus::has_flag(flags, ValFlags::Encrypted);

  if (is_comp != (codec != CompressionCodec::None) || is_enc != (enc != EncAlgo::None))
      [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (!is_enc && !is_comp && ext.device_id == 0) {
    auto fast = read_extent_fast_path_dev0(ino, ext, phys_blocks, byte_off_in_ext, out);
    if (!fast) {
      return std::unexpected(fast.error());
    }

    if (*fast) {
      return {};
    }
  }

  if (is_enc) {
    if (!is_encrypted_enc_algo(enc)) [[unlikely]] {
      return std::unexpected(FsError::Unsupported);
    }

    if (!m_unlocked) [[unlikely]] {
      return std::unexpected(FsError::Locked);
    }
  }

  if (is_comp && codec != CompressionCodec::Lz4) [[unlikely]] {
    return std::unexpected(FsError::Unsupported);
  }

  AlignedPage<Cache> phys_buf{m_cache, ext.physical_len};
  if (!phys_buf.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto phys_span = phys_buf.span().first(ext.physical_len);
  if (auto r = read_and_heal_extent_raw(ino, ext_start_off, de, flags, phys_span,
                                        /*bypass_cache=*/false, /*decrypt_output=*/is_enc);
      !r) {
    if (is_enc) {
      ulib::crypto::secure_zero(phys_span);
    }

    return r;
  }

  if (!is_comp) {
    if (ext.physical_len != ext.logical_len) [[unlikely]] {
      ulib::crypto::secure_zero(phys_span);
      return std::unexpected(FsError::CorruptNode);
    }

    std::memcpy(out.data(), phys_span.data() + static_cast<std::size_t>(byte_off_in_ext),
                out.size());
    if (is_enc) {
      ulib::crypto::secure_zero(phys_span);
    }

    return {};
  }

  return decompress_extent_range_lz4(ext, phys_span, byte_off_in_ext, out, is_enc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_slice(
    std::uint64_t ino, std::uint64_t ext_start_off, const DecodedExtent& de, ValFlags flags,
    std::uint64_t rel_blk_idx, std::size_t in_blk, std::span<std::byte> out) noexcept {
  const ExtentPtr& ext = de.ext;
  std::uint64_t log_blocks = ext.logical_len / BLOCK_SIZE;
  if (log_blocks == 0 || (ext.logical_len % BLOCK_SIZE) != 0 || rel_blk_idx >= log_blocks ||
      in_blk > BLOCK_SIZE || out.size() > BLOCK_SIZE - in_blk) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  return read_and_verify_extent_range(ino, ext_start_off, de, flags,
                                      rel_blk_idx * BLOCK_SIZE + in_blk, out);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_verify_extent_block(
    std::uint64_t ino, std::uint64_t ext_start_off, const DecodedExtent& de, ValFlags flags,
    std::uint64_t rel_blk_idx, std::span<std::byte> out_block) noexcept {
  if (out_block.size() < BLOCK_SIZE) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_and_verify_extent_slice(ino, ext_start_off, de, flags, rel_blk_idx, 0,
                                      out_block.first(BLOCK_SIZE));
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename VerifyFn>
Result<bool> Volume<Dev, Cache, Rt>::recover_mirror_extent(const DecodedExtent& de,
                                                           std::uint32_t phys_blocks,
                                                           bool primary_online,
                                                           std::span<std::byte> out_raw,
                                                           VerifyFn&& verify_raw) noexcept {
  const ExtentPtr& ext = de.ext;
  RedundancyProfile red = extent_redundancy(ext);
  std::uint32_t copies = (red == RedundancyProfile::Mirror3) ? 3u : 2u;

  for (std::uint32_t c = 1; c < copies; ++c) {
    std::uint16_t mirror_dev = (de.is_cross_device() && (c - 1) < de.replica_count)
                                   ? de.replicas[c - 1].device_id
                                   : ext.device_id;
    std::uint64_t mirror_lba =
        (de.is_cross_device() && (c - 1) < de.replica_count)
            ? de.replicas[c - 1].physical_lba
            : (ext.physical_lba + static_cast<std::uint64_t>(c) * phys_blocks);
    DeviceDescriptor desc{};
    if (m_devices.get(mirror_dev, desc) && desc.state == DeviceState::Offline) {
      continue;
    }

    if (!read_blocks_on(mirror_dev, mirror_lba, phys_blocks, out_raw) || !verify_raw(out_raw)) {
      continue;
    }

    if (!m_read_only && primary_online &&
        write_blocks_on(ext.device_id, ext.physical_lba, phys_blocks, out_raw, /*fua=*/true)) {
      ++m_data_self_heal_count;
    }

    return true;
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename VerifyFn>
Result<bool> Volume<Dev, Cache, Rt>::recover_ecrs_extent(const DecodedExtent& de,
                                                         std::uint32_t phys_blocks,
                                                         bool primary_rd_ok, bool primary_online,
                                                         std::span<std::byte> out_raw,
                                                         VerifyFn&& verify_raw) noexcept {
  const ExtentPtr& ext = de.ext;
  std::uint16_t parity_dev = de.is_cross_device() ? de.replicas[0].device_id : ext.device_id;
  std::uint64_t parity_lba =
      de.is_cross_device() ? de.replicas[0].physical_lba : (ext.physical_lba + phys_blocks);
  DeviceDescriptor desc{};
  if (m_devices.get(parity_dev, desc) && desc.state == DeviceState::Offline) {
    return false;
  }

  if (!primary_rd_ok) {
    // For N=1 data block, XOR parity equals the data block itself.
    if (phys_blocks == 1 && de.is_cross_device() &&
        read_blocks_on(parity_dev, parity_lba, 1, out_raw) && verify_raw(out_raw)) {
      return true;
    }

    return false;
  }

  AlignedPage<Cache> parity{m_cache, BLOCK_SIZE};
  AlignedPage<Cache> saved{m_cache, BLOCK_SIZE};
  if (!parity.valid() || !saved.valid() ||
      !read_blocks_on(parity_dev, parity_lba, 1, parity.span())) {
    return false;
  }

  for (std::uint32_t bad_b = 0; bad_b < phys_blocks; ++bad_b) {
    std::byte* slot = out_raw.data() + static_cast<std::size_t>(bad_b) * BLOCK_SIZE;
    std::memcpy(saved.data(), slot, BLOCK_SIZE);
    std::memcpy(slot, parity.data(), BLOCK_SIZE);
    std::span<std::byte, BLOCK_SIZE> slot_span{slot, BLOCK_SIZE};
    for (std::uint32_t j = 0; j < phys_blocks; ++j) {
      if (j == bad_b) {
        continue;
      }

      std::span<const std::byte, BLOCK_SIZE> other{
          out_raw.data() + static_cast<std::size_t>(j) * BLOCK_SIZE, BLOCK_SIZE};
      xor_block_inplace(slot_span, other);
    }

    if (verify_raw(out_raw)) {
      if (!m_read_only && primary_online &&
          write_blocks_on(ext.device_id, ext.physical_lba + bad_b, 1, slot_span, /*fua=*/true)) {
        ++m_data_self_heal_count;
      }

      return true;
    }

    std::memcpy(slot, saved.data(), BLOCK_SIZE);
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::read_and_heal_extent_raw(
    std::uint64_t ino, std::uint64_t ext_start_off, const DecodedExtent& de, ValFlags flags,
    std::span<std::byte> out_raw, bool bypass_cache, bool decrypt_output) noexcept {
  const ExtentPtr& ext = de.ext;
  std::uint32_t phys_blocks = ext.physical_len / BLOCK_SIZE;
  bool is_enc = erebus::has_flag(flags, ValFlags::Encrypted);
  EncAlgo enc = extent_encryption(ext);

  if (is_enc) {
    if (!is_encrypted_enc_algo(enc)) [[unlikely]] {
      return std::unexpected(FsError::Unsupported);
    }

    if (!m_unlocked) [[unlikely]] {
      return std::unexpected(FsError::Locked);
    }
  }

  VolumeKey inode_key{};
  ulib::crypto::xchacha20_poly1305::Nonce nonce{};
  std::array<std::byte, 58> aad{};
  if (is_enc) {
    inode_key = derive_inode_key(ino);
    nonce = derive_extent_nonce(ino, ext_start_off, ext.generation);
    aad = build_extent_aad(ino, ext_start_off, ext, flags);
  }

  struct KeyWiper {
    VolumeKey& key;
    bool active;
    ~KeyWiper() noexcept {
      if (active) {
        ulib::crypto::secure_zero(key);
      }
    }
  } key_wiper{inode_key, is_enc};

  auto verify_raw = [&](std::span<const std::byte> cand) noexcept -> bool {
    if (!is_enc) {
      return ulib::crypto::Blake3::hash<16>(cand) == ext.checksum;
    }

    return aead_verify_tag(enc, inode_key, nonce, aad, cand, ext.checksum);
  };

  auto finish_healed = [&]() noexcept -> Result<void> {
    if (is_enc && decrypt_output) {
      if (!aead_open_in_place(enc, inode_key, nonce, aad, out_raw, ext.checksum)) [[unlikely]] {
        ulib::crypto::secure_zero(out_raw);
        return std::unexpected(FsError::AuthFailed);
      }
    }

    return {};
  };

  auto read_copy = [&](std::uint64_t base_lba, std::span<std::byte> dst) noexcept -> Result<void> {
    if (ext.device_id != 0 || bypass_cache) {
      if (ext.device_id == 0 && phys_blocks == 1) {
        return read_block_direct(base_lba, dst);
      }

      return read_blocks_on(ext.device_id, base_lba, phys_blocks, dst);
    }

    for (std::uint32_t b = 0; b < phys_blocks; ++b) {
      auto pinned = m_block_cache.get_or_read(base_lba + b, ino);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      std::memcpy(dst.data() + static_cast<std::size_t>(b) * BLOCK_SIZE, pinned->data(),
                  BLOCK_SIZE);
    }

    return {};
  };

  DeviceDescriptor primary_desc{};
  bool primary_online =
      !m_devices.get(ext.device_id, primary_desc) || primary_desc.state != DeviceState::Offline;
  Result<void> rd =
      primary_online ? read_copy(ext.physical_lba, out_raw) : std::unexpected(FsError::NotFound);
  if (rd) {
    bool ok = (is_enc && decrypt_output)
                  ? aead_open_in_place(enc, inode_key, nonce, aad, out_raw, ext.checksum)
                  : verify_raw(out_raw);

    if (ok) {
      return {};
    }
  }

  RedundancyProfile red = extent_redundancy(ext);
  if (red == RedundancyProfile::Mirror2 || red == RedundancyProfile::Mirror3) {
    auto healed = recover_mirror_extent(de, phys_blocks, primary_online, out_raw, verify_raw);
    if (healed && *healed) {
      return finish_healed();
    }
  } else if (red == RedundancyProfile::EcRs) {
    // aes256_gcm_siv::open_in_place wipes out_raw on auth failure; re-read raw ciphertext
    // so EC parity reconstruction has intact peer blocks to XOR against.
    if (is_enc && decrypt_output && rd.has_value()) {
      rd = read_copy(ext.physical_lba, out_raw);
    }

    auto healed =
        recover_ecrs_extent(de, phys_blocks, rd.has_value(), primary_online, out_raw, verify_raw);
    if (healed && *healed) {
      return finish_healed();
    }
  }

  if (is_enc) {
    ulib::crypto::secure_zero(out_raw);
  }

  return std::unexpected(is_enc ? FsError::AuthFailed : FsError::ChecksumMismatch);
}
}  // namespace orbis

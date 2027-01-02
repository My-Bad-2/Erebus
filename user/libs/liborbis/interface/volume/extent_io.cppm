export module erebus.orbis:volume_extent_io;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>>
Volume<Dev, Cache, Rt>::try_compress_extent(std::span<const std::byte> plaintext,
                                            CompressionCodec codec, bool encrypt) noexcept {
  if (!is_compressed_codec(codec) || !passes_incompressibility_gate(codec, plaintext)) {
    return std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>{};
  }

  std::size_t chunk_bytes = compression_chunk_bytes(codec);
  if (chunk_bytes == 0) {
    return std::optional<std::pair<AlignedPage<Cache>, std::uint32_t>>{};
  }

  AlignedPage<Cache> comp_buf{m_cache, plaintext.size()};
  if (!comp_buf.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  comp_buf.zero();
  std::uint32_t logical_blocks = static_cast<std::uint32_t>(plaintext.size() / BLOCK_SIZE);
  std::uint32_t chunk_count =
      static_cast<std::uint32_t>((plaintext.size() + chunk_bytes - 1) / chunk_bytes);
  std::size_t table_bytes = sizeof(CompressedExtentHeader) +
                            (static_cast<std::size_t>(chunk_count) + 1) * sizeof(std::uint32_t);
  std::size_t cursor = table_bytes;
  bool comp_ok = (table_bytes < plaintext.size());

  for (std::uint32_t c = 0; comp_ok && c < chunk_count; ++c) {
    std::size_t src_off = static_cast<std::size_t>(c) * chunk_bytes;
    std::size_t src_len = std::min(chunk_bytes, plaintext.size() - src_off);
    auto src_chunk = plaintext.subspan(src_off, src_len);

    if (cursor >= plaintext.size()) {
      comp_ok = false;
      break;
    }

    std::size_t avail = plaintext.size() - cursor;
    auto written = compress_chunk(codec, src_chunk, comp_buf.span().subspan(cursor, avail));
    std::uint32_t start_entry = static_cast<std::uint32_t>(cursor);

    if (written && *written > 0 && *written < src_len && *written <= avail) {
      cursor += *written;
    } else if (src_len <= avail) {
      std::memcpy(comp_buf.data() + cursor, src_chunk.data(), src_len);
      start_entry |= COMPRESS_CHUNK_RAW_FLAG;
      cursor += src_len;
    } else {
      comp_ok = false;
      break;
    }

    ulib::endian::store_le32(comp_buf.span()
                                 .subspan(sizeof(CompressedExtentHeader) +
                                          static_cast<std::size_t>(c) * sizeof(std::uint32_t))
                                 .template first<4>(),
                             start_entry);
  }

  if (comp_ok) {
    ulib::endian::store_le32(
        comp_buf.span()
            .subspan(sizeof(CompressedExtentHeader) +
                     static_cast<std::size_t>(chunk_count) * sizeof(std::uint32_t))
            .template first<4>(),
        static_cast<std::uint32_t>(cursor));

    std::size_t padded_bytes = ulib::maths::align_up(cursor, static_cast<std::size_t>(BLOCK_SIZE));
    std::uint32_t comp_blocks = static_cast<std::uint32_t>(padded_bytes / BLOCK_SIZE);
    if (comp_blocks > 0 && comp_blocks < logical_blocks) {
      CompressedExtentHeader hdr{};
      hdr.magic = compression_extent_magic(codec);
      hdr.chunk_size = static_cast<std::uint32_t>(chunk_bytes);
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
  std::uint8_t extra_needed = redundancy_extra_stripes(red);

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
    std::uint32_t copies = 1u + redundancy_extra_stripes(red);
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
               (*pol)->profile == WorkloadProfile::ArchiveImmutable &&
               desired_codec == CompressionCodec::None) {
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

  bool try_compress =
      is_compressed_codec(desired_codec) && !(encrypt && strict_conf) && (logical_blocks >= 2);
  if (try_compress) {
    auto comp = try_compress_extent(plaintext, desired_codec, encrypt);
    if (!comp) {
      return std::unexpected(comp.error());
    }

    if (*comp) {
      staged = std::move((*comp)->first);
      phys_blocks = (*comp)->second;
      phys_rw = staged.span().first(phys_blocks * BLOCK_SIZE);
      phys_ro = phys_rw;
      used_codec = desired_codec;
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

    VolumeKey inode_key = derive_inode_key(m_smk, m_sb.uuid, m_sb.crypto.key_epoch, ino);
    auto nonce =
        derive_extent_nonce(m_sb.uuid, m_sb.crypto.key_epoch, ino, logical_offset, ext.generation);
    auto aad =
        build_extent_aad(m_sb.uuid, m_sb.crypto.key_epoch, ino, logical_offset, ext, val_flags);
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
Result<void> Volume<Dev, Cache, Rt>::decompress_extent_range(
    const ExtentPtr& ext, CompressionCodec codec, std::span<std::byte> phys_span,
    std::uint64_t byte_off_in_ext, std::span<std::byte> out, bool is_enc) noexcept {
  auto fail = [&](FsError err) noexcept -> Result<void> {
    if (is_enc) {
      ulib::crypto::secure_zero(phys_span);
    }

    return std::unexpected(err);
  };

  std::uint32_t expected_magic = compression_extent_magic(codec);
  std::size_t max_chunk_bytes = compression_chunk_bytes(codec);
  if (expected_magic == 0 || max_chunk_bytes == 0) [[unlikely]] {
    return fail(FsError::Unsupported);
  }

  if (phys_span.size() < sizeof(CompressedExtentHeader)) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  CompressedExtentHeader hdr{};
  std::memcpy(&hdr, phys_span.data(), sizeof(hdr));
  if (hdr.magic != expected_magic || hdr.flags != 0 || hdr.chunk_size == 0 ||
      hdr.chunk_size > max_chunk_bytes || hdr.chunk_count == 0) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  std::uint64_t expected_chunks = (ext.logical_len + hdr.chunk_size - 1) / hdr.chunk_size;
  if (hdr.chunk_count != expected_chunks) [[unlikely]] {
    return fail(FsError::CorruptNode);
  }

  std::size_t table_bytes = sizeof(CompressedExtentHeader) +
                            (static_cast<std::size_t>(hdr.chunk_count) + 1) * sizeof(std::uint32_t);
  if (table_bytes > phys_span.size()) [[unlikely]] {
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
  auto wipe_scratch = [&]() noexcept {
    if (!is_enc) {
      return;
    }

    if (dec_buf.valid()) {
      ulib::crypto::secure_zero(dec_buf.span());
    }

    ulib::crypto::secure_zero(phys_span);
  };

  auto fail_wipe_out = [&](FsError err) noexcept -> Result<void> {
    // Wipe caller buffer on partial multi-chunk failure so corrupt/partial bytes never escape.
    if (!out.empty()) {
      if (is_enc) {
        ulib::crypto::secure_zero(out);
      } else {
        std::memset(out.data(), 0, out.size());
      }
    }

    wipe_scratch();
    return std::unexpected(err);
  };

  for (std::uint32_t c = first_chunk; c <= last_chunk; ++c) {
    std::size_t off_pos =
        sizeof(CompressedExtentHeader) + static_cast<std::size_t>(c) * sizeof(std::uint32_t);
    std::uint32_t entry_start =
        ulib::endian::load_le32(phys_span.subspan(off_pos).template first<4>());
    std::uint32_t entry_end = ulib::endian::load_le32(
        phys_span.subspan(off_pos + sizeof(std::uint32_t)).template first<4>());

    bool is_raw = (entry_start & COMPRESS_CHUNK_RAW_FLAG) != 0;
    bool end_is_raw = (entry_end & COMPRESS_CHUNK_RAW_FLAG) != 0;
    if (c + 1 == hdr.chunk_count && end_is_raw) [[unlikely]] {
      return fail_wipe_out(FsError::CorruptNode);
    }

    std::size_t chunk_start = entry_start & ~COMPRESS_CHUNK_RAW_FLAG;
    std::size_t chunk_end = entry_end & ~COMPRESS_CHUNK_RAW_FLAG;
    if (chunk_start < table_bytes || chunk_end <= chunk_start || chunk_end > phys_span.size())
        [[unlikely]] {
      return fail_wipe_out(FsError::CorruptNode);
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
        return fail_wipe_out(FsError::CorruptNode);
      }

      std::memcpy(dst, chunk_src.data() + in_chunk, copy_len);
      continue;
    }

    if (!dec_buf.valid()) {
      dec_buf = AlignedPage<Cache>{m_cache, hdr.chunk_size};
      if (!dec_buf.valid()) [[unlikely]] {
        return fail_wipe_out(FsError::OutOfMemory);
      }
    }

    auto decoded = decompress_chunk(codec, chunk_src, dec_buf.span().first(expected_chunk_len));
    if (!decoded || *decoded != expected_chunk_len) [[unlikely]] {
      return fail_wipe_out(FsError::CorruptNode);
    }

    std::memcpy(dst, dec_buf.data() + in_chunk, copy_len);
  }

  wipe_scratch();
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

  if (is_comp && !is_compressed_codec(codec)) [[unlikely]] {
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

  return decompress_extent_range(ext, codec, phys_span, byte_off_in_ext, out, is_enc);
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
    inode_key = derive_inode_key(m_smk, m_sb.uuid, m_sb.crypto.key_epoch, ino);
    nonce =
        derive_extent_nonce(m_sb.uuid, m_sb.crypto.key_epoch, ino, ext_start_off, ext.generation);
    aad = build_extent_aad(m_sb.uuid, m_sb.crypto.key_epoch, ino, ext_start_off, ext, flags);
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

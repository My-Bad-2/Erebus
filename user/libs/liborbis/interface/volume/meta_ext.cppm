export module erebus.orbis:volume_meta_ext;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::setxattr(std::uint64_t ino, std::string_view name,
                                              std::span<const std::byte> value) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN || value.size() > MAX_XATTR_VALUE_BYTES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  // Scan the full hash bucket so a deleted slot cannot mask an existing name at a higher
  // disambiguator and create duplicate entries.
  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found_slot = false;
  std::uint16_t match_slot = 0;
  std::uint32_t first_free = 0;
  bool found_hole = false;
  FsError scan_err = FsError::Ok;

  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            if (!found_hole) {
              if (k.disambiguator == first_free) {
                ++first_free;
              } else if (k.disambiguator > first_free) {
                found_hole = true;
              }
            }

            std::string_view existing_name{
                reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)), hdr.name_len};
            if (existing_name == name) {
              found_slot = true;
              match_slot = k.disambiguator;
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

  if (!found_slot && first_free > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  std::uint16_t slot = found_slot ? match_slot : static_cast<std::uint16_t>(first_free);

  std::array<std::byte, sizeof(XattrValHeader) + MAX_XATTR_NAME_LEN + MAX_XATTR_VALUE_BYTES>
      scratch{};
  XattrValHeader hdr{};
  hdr.name_len = static_cast<std::uint16_t>(name.size());
  hdr.value_len = static_cast<std::uint16_t>(value.size());
  std::size_t total = sizeof(hdr) + name.size() + value.size();
  std::memcpy(scratch.data(), &hdr, sizeof(hdr));
  std::memcpy(scratch.data() + sizeof(hdr), name.data(), name.size());
  if (!value.empty()) {
    std::memcpy(scratch.data() + sizeof(hdr) + name.size(), value.data(), value.size());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = put_main_record(xattr_key(ino, h, slot), std::span{scratch}.first(total), gen,
                               AllocClass::User);
      !r) {
    return r;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::getxattr(std::uint64_t ino, std::string_view name,
                                                     std::span<std::byte> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found = false;
  std::size_t val_len = 0;
  FsError scan_err = FsError::Ok;

  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key&, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view cand{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            if (cand == name) {
              found = true;
              val_len = hdr.value_len;
              if (!out.empty()) {
                if (out.size() < val_len) {
                  scan_err = FsError::OutOfBounds;
                  return false;
                }

                if (val_len > 0) {
                  std::memcpy(out.data(), dec->second.data() + sizeof(hdr) + hdr.name_len, val_len);
                }
              }

              return false;
            }

            return true;
          });
      !r) {
    return std::unexpected(r.error());
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  return val_len;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::removexattr(std::uint64_t ino,
                                                 std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (name.empty() || name.size() > MAX_XATTR_NAME_LEN) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = xattr_key(ino, h, 0);
  Key hi = xattr_key(ino, h, std::numeric_limits<std::uint16_t>::max());

  Key target{};
  bool found = false;
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view cand{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            if (cand == name) {
              target = k;
              found = true;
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

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = erase_main_record(target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::listxattr(std::uint64_t ino, Fn&& visitor) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  Key lo = xattr_key(ino, 0, 0);
  Key hi = xattr_key(ino, std::numeric_limits<std::uint64_t>::max(),
                     std::numeric_limits<std::uint16_t>::max());
  FsError scan_err = FsError::Ok;
  if (auto r = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key&, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() < sizeof(XattrValHeader)) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            XattrValHeader hdr{};
            std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
            if (dec->second.size() != sizeof(hdr) + hdr.name_len + hdr.value_len) {
              scan_err = FsError::CorruptNode;
              return false;
            }

            std::string_view name{reinterpret_cast<const char*>(dec->second.data() + sizeof(hdr)),
                                  hdr.name_len};
            return visitor(name);
          });
      !r) {
    return r;
  }

  return scan_err == FsError::Ok ? Result<void>{} : std::unexpected(scan_err);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_acl(std::uint64_t ino,
                                             std::span<const AclEntry> entries) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (entries.size() > MAX_ACL_ENTRIES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (entries.empty()) {
    if (auto er = erase_main_record(acl_key(ino), gen, AllocClass::Reclaim);
        !er && er.error() != FsError::NotFound) {
      return er;
    }
  } else {
    std::array<std::byte, sizeof(AclValHeader) + MAX_ACL_ENTRIES * sizeof(AclEntry)> buf{};
    AclValHeader hdr{.entry_count = static_cast<std::uint16_t>(entries.size()), .version = 1};
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    std::memcpy(buf.data() + sizeof(hdr), entries.data(), entries.size() * sizeof(AclEntry));

    if (auto r = put_main_record(
            acl_key(ino), std::span{buf}.first(sizeof(hdr) + entries.size() * sizeof(AclEntry)),
            gen, AllocClass::User);
        !r) {
      return r;
    }

    // Losslessly degrade Allow entries for Owner/Group/Everyone into POSIX rwx bits.
    std::uint32_t posix = 0;
    auto to_rwx = [](AclPerm p) noexcept -> std::uint32_t {
      std::uint32_t bits = 0;
      if (ulib::has_flag(p, AclPerm::Read)) bits |= 4u;
      if (ulib::has_flag(p, AclPerm::Write)) bits |= 2u;
      if (ulib::has_flag(p, AclPerm::Execute)) bits |= 1u;
      return bits;
    };

    for (const AclEntry& e : entries) {
      if (e.type != AclType::Allow) {
        continue;
      }

      if (e.tag == AclTag::Owner) {
        posix |= to_rwx(e.perms) << 6;
      } else if (e.tag == AclTag::Group) {
        posix |= to_rwx(e.perms) << 3;
      } else if (e.tag == AclTag::Everyone) {
        posix |= to_rwx(e.perms);
      }
    }

    inode->mode = (inode->mode & ~0777u) | posix;
  }

  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::get_acl(std::uint64_t ino,
                                                    std::span<AclEntry> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (auto st = read_inode(ino); !st) {
    return std::unexpected(st.error());
  }

  std::array<std::byte, sizeof(AclValHeader) + MAX_ACL_ENTRIES * sizeof(AclEntry)> buf{};
  auto rec = get_main_record(acl_key(ino), buf);
  if (!rec) {
    return std::unexpected(rec.error());
  }

  if (rec->second < sizeof(AclValHeader)) {
    return std::unexpected(FsError::CorruptNode);
  }

  AclValHeader hdr{};
  std::memcpy(&hdr, buf.data(), sizeof(hdr));
  if (hdr.entry_count > MAX_ACL_ENTRIES ||
      rec->second != sizeof(hdr) + static_cast<std::size_t>(hdr.entry_count) * sizeof(AclEntry)) {
    return std::unexpected(FsError::CorruptNode);
  }

  if (!out.empty()) {
    if (out.size() < hdr.entry_count) {
      return std::unexpected(FsError::OutOfBounds);
    }

    if (hdr.entry_count > 0) {
      std::memcpy(out.data(), buf.data() + sizeof(hdr),
                  static_cast<std::size_t>(hdr.entry_count) * sizeof(AclEntry));
    }
  }

  return hdr.entry_count;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::remove_acl(std::uint64_t ino) noexcept {
  return set_acl(ino, {});
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<Checksum256> Volume<Dev, Cache, Rt>::compute_verity_root(std::uint64_t ino,
                                                                std::uint64_t file_size) noexcept {
  auto finalize_root = [file_size](const Checksum256& tree_root) noexcept -> Checksum256 {
    // Separate root domain from leaf/internal nodes and bind file_size directly into root_hash.
    std::array<std::byte, sizeof(std::uint64_t) + sizeof(std::uint32_t)> meta{};
    auto view = std::span{meta};
    ulib::endian::store_le64(view.first<8>(), file_size);
    ulib::endian::store_le32(view.subspan(8).first<4>(), FSVERITY_BLOCK_SIZE);

    auto rh = ulib::crypto::Blake3::derive_key("orbis v1 fsverity-root");
    rh.update(meta);
    rh.update(tree_root);
    Checksum256 out{};
    rh.finalize(out);
    return out;
  };

  if (file_size == 0) {
    std::array<std::byte, 8> zero_len{};
    return finalize_root(
        ulib::crypto::Blake3::hash_derive_key<32>("orbis v1 fsverity-empty", zero_len));
  }

  AlignedPage<Cache> page{m_cache};
  if (!page.valid()) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto hash_parent = [](const Checksum256& left, const Checksum256& right) noexcept -> Checksum256 {
    auto h = ulib::crypto::Blake3::derive_key("orbis v1 fsverity-node");
    h.update(left);
    h.update(right);
    Checksum256 out{};
    h.finalize(out);
    return out;
  };

  // O(log N) streaming binary Merkle stack (56 levels covers up to 2^56 * 4 KiB).
  std::array<Checksum256, 56> stack{};
  std::size_t depth = 0;
  std::uint64_t num_blocks = (file_size / BLOCK_SIZE) + ((file_size % BLOCK_SIZE) != 0 ? 1 : 0);

  for (std::uint64_t blk = 0; blk < num_blocks; ++blk) {
    std::uint64_t off = blk * BLOCK_SIZE;
    std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(BLOCK_SIZE, file_size - off));
    page.zero();

    auto rd = read(ino, off, page.span().first(want));
    if (!rd) {
      if (is_encrypted()) {
        ulib::crypto::secure_zero(page.span());
      }

      return std::unexpected(rd.error());
    }

    if (*rd != want) [[unlikely]] {
      if (is_encrypted()) {
        ulib::crypto::secure_zero(page.span());
      }

      return std::unexpected(FsError::CorruptNode);
    }

    std::array<std::byte, 8> idx_le{};
    ulib::endian::store_le64(idx_le, blk);
    auto lh = ulib::crypto::Blake3::derive_key("orbis v1 fsverity-leaf");
    lh.update(idx_le);
    lh.update(page.span());

    Checksum256 cur{};
    lh.finalize(cur);

    std::uint64_t count = blk + 1;
    while ((count & 1ul) == 0 && depth > 0) {
      cur = hash_parent(stack[--depth], cur);
      count >>= 1;
    }

    stack[depth++] = cur;
  }

  if (is_encrypted()) {
    ulib::crypto::secure_zero(page.span());
  }

  while (depth > 1) {
    Checksum256 right = stack[--depth];
    Checksum256 left = stack[--depth];
    stack[depth++] = hash_parent(left, right);
  }

  return finalize_root(stack[0]);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<Checksum256> Volume<Dev, Cache, Rt>::enable_verity(std::uint64_t ino) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (!inode->is_reg()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (erebus::has_flag(inode->flags, InodeFlags::FsVerity)) {
    return std::unexpected(FsError::AlreadyExists);
  }

  auto root = compute_verity_root(ino, inode->size);
  if (!root) {
    return std::unexpected(root.error());
  }

  FsVerityDescriptor desc{};
  desc.version = FSVERITY_VERSION;
  desc.block_size = FSVERITY_BLOCK_SIZE;
  desc.file_size = inode->size;
  desc.hash_algo = CsumAlgo::Blake3;
  desc.root_hash = *root;

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = put_main_record(verity_key(ino), std::as_bytes(std::span{&desc, 1}), gen,
                               AllocClass::User);
      !r) {
    return std::unexpected(r.error());
  }

  inode->flags = inode->flags | InodeFlags::FsVerity | InodeFlags::Immutable;
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return compute_fsverity_digest(desc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<FsVerityDescriptor> Volume<Dev, Cache, Rt>::read_verity_descriptor(
    std::uint64_t ino) noexcept {
  if (!m_mounted) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (!erebus::has_flag(inode->flags, InodeFlags::FsVerity)) {
    return std::unexpected(FsError::NotFound);
  }

  FsVerityDescriptor desc{};
  auto rec = get_main_record(verity_key(ino), std::as_writable_bytes(std::span{&desc, 1}));
  if (!rec) {
    return std::unexpected(rec.error());
  }

  if (rec->second != sizeof(desc) || desc.version != FSVERITY_VERSION ||
      desc.block_size != FSVERITY_BLOCK_SIZE || desc.hash_algo != CsumAlgo::Blake3 ||
      desc.reserved0 != 0 || desc.reserved1 != 0) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  return desc;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<Checksum256> Volume<Dev, Cache, Rt>::measure_verity(std::uint64_t ino) noexcept {
  auto desc = read_verity_descriptor(ino);
  if (!desc) {
    return std::unexpected(desc.error());
  }

  return compute_fsverity_digest(*desc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::verify_verity(std::uint64_t ino) noexcept {
  if (is_encrypted() && !m_unlocked) [[unlikely]] {
    return std::unexpected(FsError::Locked);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  auto desc = read_verity_descriptor(ino);
  if (!desc) {
    return std::unexpected(desc.error());
  }

  if (inode->size != desc->file_size) [[unlikely]] {
    return std::unexpected(FsError::ChecksumMismatch);
  }

  auto computed = compute_verity_root(ino, inode->size);
  if (!computed) {
    return std::unexpected(computed.error());
  }

  if (!ulib::crypto::equal_constant_time(*computed, desc->root_hash)) [[unlikely]] {
    return std::unexpected(FsError::ChecksumMismatch);
  }

  return {};
}

}  // namespace orbis

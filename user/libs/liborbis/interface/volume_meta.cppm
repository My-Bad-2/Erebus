export module erebus.orbis:volume_meta;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<typename Volume<Dev, Cache, Rt>::ResolvedDirEnt> Volume<Dev, Cache, Rt>::find_dirent(
    std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  Key lo = dirent_key(dir_ino, h, 0);
  Key hi = dirent_key(dir_ino, h, std::numeric_limits<std::uint16_t>::max());

  bool found = false;
  bool corrupt = false;
  ResolvedDirEnt match{};
  auto r = m_tree.scan_range(
      m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
        auto decoded = decode_val(raw);
        if (!decoded || decoded->second.size() < sizeof(DirEntValHeader)) {
          corrupt = true;
          return false;
        }

        DirEntValHeader hdr{};
        std::memcpy(&hdr, decoded->second.data(), sizeof(hdr));
        if (decoded->second.size() != sizeof(DirEntValHeader) + hdr.name_len) {
          corrupt = true;
          return false;
        }

        std::string_view stored{reinterpret_cast<const char*>(decoded->second.data() + sizeof(hdr)),
                                hdr.name_len};
        if (stored == name) {
          match.hdr = hdr;
          match.name_hash = k.offset_or_hash;
          match.disambiguator = k.disambiguator;
          found = true;
          return false;
        }

        return true;
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (corrupt) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  if (!found) {
    return std::unexpected(FsError::NotFound);
  }

  return match;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint16_t> Volume<Dev, Cache, Rt>::next_free_disambiguator(
    std::uint64_t dir_ino, std::uint64_t name_hash) noexcept {
  Key lo = dirent_key(dir_ino, name_hash, 0);
  Key hi = dirent_key(dir_ino, name_hash, std::numeric_limits<std::uint16_t>::max());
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
Result<void> Volume<Dev, Cache, Rt>::insert_dirent(InodeVal& parent, std::string_view name,
                                                   std::uint64_t target_ino, FileType type,
                                                   std::uint64_t gen, AllocClass cls) noexcept {
  std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
  auto disambig = next_free_disambiguator(parent.object_id, h);
  if (!disambig) {
    return std::unexpected(disambig.error());
  }

  std::uint64_t seq = parent.next_dir_seq++;
  DirEntValHeader hdr{};
  hdr.target_ino = target_ino;
  hdr.dir_seq = seq;
  hdr.name_len = static_cast<std::uint16_t>(name.size());
  hdr.file_type = type;

  std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
  std::memcpy(raw.data(), &hdr, sizeof(hdr));
  std::memcpy(raw.data() + sizeof(hdr), name.data(), name.size());

  auto r = put_main_record(dirent_key(parent.object_id, h, *disambig),
                           std::span{raw.data(), sizeof(hdr) + name.size()}, gen, cls);
  if (!r) {
    return r;
  }

  DirSeqVal seq_val{h, *disambig, 0, 0};
  if (r = put_main_record(dirseq_key(parent.object_id, seq), std::as_bytes(std::span{&seq_val, 1}),
                          gen, cls);
      !r) {
    return r;
  }

  parent.size += 1;
  parent.mtime_ns = m_rt.now_ns();
  parent.ctime_ns = parent.mtime_ns;
  return write_inode(parent, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::remove_dirent(InodeVal& parent, const ResolvedDirEnt& ent,
                                                   std::uint64_t gen, AllocClass cls) noexcept {
  auto r =
      erase_main_record(dirent_key(parent.object_id, ent.name_hash, ent.disambiguator), gen, cls);
  if (!r) {
    return r;
  }

  if (r = erase_main_record(dirseq_key(parent.object_id, ent.hdr.dir_seq), gen, cls); !r) {
    return r;
  }

  if (parent.size > 0) {
    parent.size -= 1;
  }

  parent.mtime_ns = m_rt.now_ns();
  parent.ctime_ns = parent.mtime_ns;
  return write_inode(parent, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::is_dir_empty(std::uint64_t dir_ino) noexcept {
  bool has_entry = false;
  Key lo = dirent_key(dir_ino, 0, 0);
  Key hi = dirent_key(dir_ino, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max());

  auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                             [&](const Key&, std::span<const std::byte>) noexcept {
                               has_entry = true;
                               return false;
                             });
  if (!r) {
    return std::unexpected(r.error());
  }

  return !has_entry;
}

// Dynamic DFS stack (backed by PageCacheBackend) rejects moving a directory into any descendant.
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<bool> Volume<Dev, Cache, Rt>::is_descendant(std::uint64_t candidate_ino,
                                                   std::uint64_t ancestor_ino) noexcept {
  if (candidate_ino == ancestor_ino) {
    return true;
  }

  if (candidate_ino == ROOT_INODE_ID) {
    return false;
  }

  std::size_t cap_bytes = BLOCK_SIZE;
  AlignedPage<Cache> stack_buf{m_cache, cap_bytes};
  if (!stack_buf.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::size_t sp = 0;
  auto push_dir = [&](std::uint64_t ino) noexcept -> Result<void> {
    std::size_t cap_entries = cap_bytes / sizeof(std::uint64_t);
    if (sp == cap_entries) {
      if (cap_bytes > std::numeric_limits<std::size_t>::max() / 2) {
        return std::unexpected(FsError::OutOfMemory);
      }

      std::size_t next_bytes = cap_bytes * 2;
      AlignedPage<Cache> grown{m_cache, next_bytes};
      if (!grown.valid()) {
        return std::unexpected(FsError::OutOfMemory);
      }

      std::memcpy(grown.data(), stack_buf.data(), sp * sizeof(std::uint64_t));
      stack_buf = std::move(grown);
      cap_bytes = next_bytes;
    }

    auto* arr = reinterpret_cast<std::uint64_t*>(stack_buf.data());
    arr[sp++] = ino;
    return {};
  };

  if (auto p = push_dir(ancestor_ino); !p) {
    return std::unexpected(p.error());
  }

  while (sp > 0) {
    std::uint64_t cur = reinterpret_cast<const std::uint64_t*>(stack_buf.data())[--sp];
    Key lo = dirent_key(cur, 0, 0);
    Key hi = dirent_key(cur, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    bool matched = false;
    bool corrupt = false;
    FsError push_err = FsError::Ok;
    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key&, std::span<const std::byte> raw) noexcept {
                                 auto dec = decode_val(raw);
                                 if (!dec || dec->second.size() < sizeof(DirEntValHeader)) {
                                   corrupt = true;
                                   return false;
                                 }

                                 DirEntValHeader hdr{};
                                 std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
                                 if (hdr.file_type != FileType::Directory) {
                                   return true;
                                 }

                                 if (hdr.target_ino == candidate_ino) {
                                   matched = true;
                                   return false;
                                 }

                                 if (auto p = push_dir(hdr.target_ino); !p) {
                                   push_err = p.error();
                                   return false;
                                 }

                                 return true;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (corrupt) {
      return std::unexpected(FsError::CorruptNode);
    }

    if (push_err != FsError::Ok) {
      return std::unexpected(push_err);
    }

    if (matched) {
      return true;
    }
  }

  return false;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::erase_inode_records_of_type(std::uint64_t ino, RecordType type,
                                                                 std::uint64_t gen,
                                                                 AllocClass cls) noexcept {
  Key lo{ino, 0, 0, 0, type, KeyFlags::None};
  Key hi{ino,  std::numeric_limits<std::uint64_t>::max(),
         0,    std::numeric_limits<std::uint16_t>::max(),
         type, KeyFlags::None};

  while (true) {
    std::array<Key, 32> batch{};
    std::size_t n = 0;
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte>) noexcept {
                                    batch[n++] = k;
                                    return n < batch.size();
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (n == 0) {
      return {};
    }

    for (std::size_t i = 0; i < n; ++i) {
      if (auto er = erase_main_record(batch[i], gen, cls); !er) {
        return er;
      }
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::reclaim_inode_data_and_record(const InodeVal& inode,
                                                                   std::uint64_t gen,
                                                                   AllocClass cls) noexcept {
  if (inode.blocks == 0) {
    if (auto er = erase_main_record(inline_key(inode.object_id), gen, cls);
        !er && er.error() != FsError::NotFound) {
      return er;
    }
  } else if (auto r = erase_all_extents(inode.object_id, gen, cls); !r) {
    return r;
  }

  // CoW erases preserve any active snapshot's Xattr and Acl records.
  if (auto r = erase_inode_records_of_type(inode.object_id, RecordType::Xattr, gen, cls); !r) {
    return r;
  }

  if (auto r = erase_inode_records_of_type(inode.object_id, RecordType::Acl, gen, cls); !r) {
    return r;
  }

  if (auto r = erase_inode_records_of_type(inode.object_id, RecordType::Policy, gen, cls); !r) {
    return r;
  }

  if (quotas_enabled()) {
    if (inode.blocks == 0 && inode.size > 0) {
      if (auto qb = quota_check_and_bill_bytes(inode.uid, -static_cast<std::int64_t>(inode.size), 0,
                                               gen, AllocClass::Reclaim);
          !qb) {
        return qb;
      }
    }

    if (auto qi = quota_check_and_bill_inode(inode.uid, -1, gen, AllocClass::Reclaim); !qi) {
      return qi;
    }
  }

  (void)m_inode_parent_hint.erase(inode.object_id);
  (void)m_inode_stream_hint.erase(inode.object_id);
  return erase_main_record(inode_key(inode.object_id), gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::release_unlinked_inode(InodeVal& target, std::uint64_t gen,
                                                            AllocClass cls) noexcept {
  if (target.nlink > 1) {
    target.nlink -= 1;
    target.ctime_ns = m_rt.now_ns();
    return write_inode(target, gen, cls);
  }

  if (open_refcount(target.object_id) > 0) {
    target.nlink = 0;
    target.ctime_ns = m_rt.now_ns();
    if (auto r = write_inode(target, gen, cls); !r) {
      return r;
    }

    OrphanVal ov{target.object_id};
    return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                           cls);
  }

  return reclaim_inode_data_and_record(target, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::release_unlinked_dir(InodeVal& target, std::uint64_t gen,
                                                          AllocClass cls) noexcept {
  if (open_refcount(target.object_id) > 0) {
    target.nlink = 0;
    target.ctime_ns = m_rt.now_ns();
    if (auto r = write_inode(target, gen, cls); !r) {
      return r;
    }

    OrphanVal ov{target.object_id};
    return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                           cls);
  }

  return reclaim_inode_data_and_record(target, gen, cls);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::reclaim_orphans() noexcept {
  std::size_t reclaimed = 0;
  Key lo = orphan_key(0);
  Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());

  while (true) {
    std::optional<std::uint64_t> orphan_ino{};
    bool corrupt = false;
    auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                  [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                    auto dec = decode_val(raw);
                                    if (!dec || dec->second.size() != sizeof(OrphanVal)) {
                                      corrupt = true;
                                      return false;
                                    }

                                    OrphanVal ov{};
                                    std::memcpy(&ov, dec->second.data(), sizeof(ov));
                                    if (ov.inode_id != k.offset_or_hash) {
                                      corrupt = true;
                                      return false;
                                    }

                                    orphan_ino = ov.inode_id;
                                    return false;
                                  });
    if (!scan) {
      return std::unexpected(scan.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!orphan_ino) {
      return reclaimed;
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    std::uint64_t gen = m_sb.generation + 1;
    auto inode = read_inode(*orphan_ino);
    if (inode) {
      if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
        return std::unexpected(r.error());
      }
    } else if (inode.error() != FsError::NotFound) {
      return std::unexpected(inode.error());
    }

    if (auto r = erase_main_record(orphan_key(*orphan_ino), gen, AllocClass::Reclaim); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    ++reclaimed;
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::open_inode(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  std::uint32_t refs = open_refcount(ino);
  if (refs == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (!m_open_refs.insert(ino, refs + 1)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::close_inode(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::uint32_t refs = open_refcount(ino);
  if (refs == 0) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (refs > 1) {
    if (!m_open_refs.insert(ino, refs - 1)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    return {};
  }

  if (!m_read_only) {
    auto inode = read_inode(ino);
    if (inode && inode->nlink == 0) {
      TxGuard tx{*this};
      if (auto r = tx.begin(); !r) {
        return r;
      }

      std::uint64_t gen = m_sb.generation + 1;
      if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
        return r;
      }

      if (auto r = erase_main_record(orphan_key(ino), gen, AllocClass::Reclaim);
          !r && r.error() != FsError::NotFound) {
        return r;
      }

      if (auto r = tx.commit(); !r) {
        return r;
      }
    } else if (!inode && inode.error() != FsError::NotFound) {
      return std::unexpected(inode.error());
    }
  }

  (void)m_open_refs.erase(ino);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<InodeVal> Volume<Dev, Cache, Rt>::stat(std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_inode(ino);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::lookup(std::uint64_t dir_ino,
                                                     std::string_view name) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  (void)m_inode_parent_hint.insert(ent->hdr.target_ino, dir_ino);
  return ent->hdr.target_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::create_file(std::uint64_t dir_ino,
                                                          std::string_view name,
                                                          std::uint32_t perms) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFREG | (perms & MODE_PERM_MASK);
  inode.nlink = 1;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Regular, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto q = quota_check_and_bill_inode(inode.uid, 1, gen, AllocClass::User); !q) {
    return std::unexpected(q.error());
  }

  if (auto inh = inherit_parent_policy(dir_ino, new_ino, gen, AllocClass::User); !inh) {
    return std::unexpected(inh.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  (void)m_inode_parent_hint.insert(new_ino, dir_ino);
  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::mkdir(std::uint64_t dir_ino, std::string_view name,
                                                    std::uint32_t perms) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (dir->nlink == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFDIR | (perms & MODE_PERM_MASK);
  inode.nlink = 2;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;
  inode.next_dir_seq = 1;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  dir->nlink += 1;
  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Directory, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto q = quota_check_and_bill_inode(inode.uid, 1, gen, AllocClass::User); !q) {
    return std::unexpected(q.error());
  }

  if (auto inh = inherit_parent_policy(dir_ino, new_ino, gen, AllocClass::User); !inh) {
    return std::unexpected(inh.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::symlink(std::uint64_t dir_ino, std::string_view name,
                                                      std::string_view target) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (auto v = validate_name(name); !v) {
    return std::unexpected(v.error());
  }

  if (target.empty() || target.size() > MAX_INLINE_DATA_BYTES) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return std::unexpected(m.error());
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  std::uint64_t gen = m_sb.generation + 1;
  std::uint64_t now = m_rt.now_ns();
  std::uint64_t new_ino = m_sb.next_object_id++;

  InodeVal inode{};
  inode.object_id = new_ino;
  inode.mode = MODE_IFLNK | 0777;
  inode.size = target.size();
  inode.nlink = 1;
  inode.atime_ns = now;
  inode.mtime_ns = now;
  inode.ctime_ns = now;
  inode.crtime_ns = now;

  if (auto r = write_inode(inode, gen); !r) {
    return std::unexpected(r.error());
  }

  auto target_bytes = std::as_bytes(std::span{target.data(), target.size()});
  if (auto r = put_main_record(inline_key(new_ino), target_bytes, gen, AllocClass::User); !r) {
    return std::unexpected(r.error());
  }

  if (auto r = insert_dirent(*dir, name, new_ino, FileType::Symlink, gen); !r) {
    return std::unexpected(r.error());
  }

  if (auto q = quota_check_and_bill_inode(inode.uid, 1, gen, AllocClass::User); !q) {
    return std::unexpected(q.error());
  }

  if (auto qb = quota_check_and_bill_bytes(inode.uid, static_cast<std::int64_t>(target.size()), 0,
                                           gen, AllocClass::User);
      !qb) {
    return std::unexpected(qb.error());
  }

  if (auto r = tx.commit(); !r) {
    return std::unexpected(r.error());
  }

  return new_ino;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::size_t> Volume<Dev, Cache, Rt>::readlink(std::uint64_t ino,
                                                     std::span<char> out) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (!inode->is_symlink()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (inode->size > MAX_INLINE_DATA_BYTES || inode->size > out.size()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
  auto res = get_main_record(inline_key(ino), buf);
  if (!res) {
    return std::unexpected(res.error());
  }

  if (res->second != inode->size) {
    return std::unexpected(FsError::CorruptNode);
  }

  std::memcpy(out.data(), buf.data(), res->second);
  return res->second;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
template <typename Fn>
Result<void> Volume<Dev, Cache, Rt>::readdir(std::uint64_t dir_ino, std::uint64_t start_seq,
                                             Fn&& visitor) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  Key lo = dirseq_key(dir_ino, start_seq);
  Key hi = dirseq_key(dir_ino, std::numeric_limits<std::uint64_t>::max());
  FsError scan_err = FsError::Ok;

  auto r = m_tree.scan_range(
      m_sb.main_root, lo, hi, [&](const Key& seq_k, std::span<const std::byte> seq_raw) noexcept {
        auto seq_dec = decode_val(seq_raw);
        if (!seq_dec || seq_dec->second.size() != sizeof(DirSeqVal)) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirSeqVal sv{};
        std::memcpy(&sv, seq_dec->second.data(), sizeof(sv));

        std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
        auto ent = get_main_record(dirent_key(dir_ino, sv.name_hash, sv.disambiguator), raw);
        if (!ent) {
          scan_err = ent.error() == FsError::NotFound ? FsError::CorruptNode : ent.error();
          return false;
        }

        if (ent->second < sizeof(DirEntValHeader)) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirEntValHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        if (ent->second != sizeof(DirEntValHeader) + hdr.name_len) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        DirEntryView view{};
        view.ino = hdr.target_ino;
        view.dir_seq = seq_k.offset_or_hash;
        view.file_type = hdr.file_type;
        view.name =
            std::string_view{reinterpret_cast<const char*>(raw.data() + sizeof(hdr)), hdr.name_len};
        return visitor(view);
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (scan_err != FsError::Ok) [[unlikely]] {
    return std::unexpected(scan_err);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::unlink(std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return m;
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  auto target = read_inode(ent->hdr.target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (target->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = release_unlinked_inode(*target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rmdir(std::uint64_t dir_ino, std::string_view name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto dir = read_inode(dir_ino);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (!dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*dir); !m) {
    return m;
  }

  auto ent = find_dirent(dir_ino, name);
  if (!ent) {
    return std::unexpected(ent.error());
  }

  auto target = read_inode(ent->hdr.target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (!target->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  if (target->size != 0) {
    return std::unexpected(FsError::DirectoryNotEmpty);
  }

  auto empty = is_dir_empty(target->object_id);
  if (!empty) {
    return std::unexpected(empty.error());
  }

  if (!*empty) {
    return std::unexpected(FsError::DirectoryNotEmpty);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (dir->nlink > 2) {
    dir->nlink -= 1;
  }

  if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = release_unlinked_dir(*target, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::rename(std::uint64_t old_dir_ino, std::string_view old_name,
                                            std::uint64_t new_dir_ino,
                                            std::string_view new_name) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(old_name); !v) {
    return v;
  }

  if (auto v = validate_name(new_name); !v) {
    return v;
  }

  auto old_dir = read_inode(old_dir_ino);
  if (!old_dir) {
    return std::unexpected(old_dir.error());
  }

  if (!old_dir->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (old_dir->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*old_dir); !m) {
    return m;
  }

  bool same_dir = (old_dir_ino == new_dir_ino);
  InodeVal new_dir = *old_dir;
  if (!same_dir) {
    auto nd = read_inode(new_dir_ino);
    if (!nd) {
      return std::unexpected(nd.error());
    }

    if (!nd->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (nd->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (auto m = check_mutable(*nd); !m) {
      return m;
    }

    new_dir = *nd;
  }

  auto src_ent = find_dirent(old_dir_ino, old_name);
  if (!src_ent) {
    return std::unexpected(src_ent.error());
  }

  auto src_ino = read_inode(src_ent->hdr.target_ino);
  if (!src_ino) {
    return std::unexpected(src_ino.error());
  }

  if (auto m = check_mutable(*src_ino); !m) {
    return m;
  }

  if (same_dir && old_name == new_name) {
    return {};
  }

  if (src_ino->is_dir() && !same_dir) {
    auto cycle = is_descendant(new_dir_ino, src_ino->object_id);
    if (!cycle) {
      return std::unexpected(cycle.error());
    }

    if (*cycle) {
      return std::unexpected(FsError::InvalidArgument);
    }
  }

  std::optional<ResolvedDirEnt> dst_ent{};
  std::optional<InodeVal> dst_ino{};
  if (auto found = find_dirent(new_dir_ino, new_name); found) {
    dst_ent = *found;
    auto di = read_inode(found->hdr.target_ino);
    if (!di) {
      return std::unexpected(di.error());
    }

    if (auto m = check_mutable(*di); !m) {
      return m;
    }

    if (src_ino->is_dir() && !di->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (!src_ino->is_dir() && di->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (di->is_dir()) {
      if (di->size != 0) {
        return std::unexpected(FsError::DirectoryNotEmpty);
      }

      auto empty = is_dir_empty(di->object_id);
      if (!empty) {
        return std::unexpected(empty.error());
      }

      if (!*empty) {
        return std::unexpected(FsError::DirectoryNotEmpty);
      }
    }

    dst_ino = *di;
  } else if (found.error() != FsError::NotFound) {
    return std::unexpected(found.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  InodeVal& dst_parent = same_dir ? *old_dir : new_dir;

  if (dst_ent) {
    if (dst_ino->is_dir() && dst_parent.nlink > 2) {
      dst_parent.nlink -= 1;
    }

    if (auto r = remove_dirent(dst_parent, *dst_ent, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (dst_ino->object_id != src_ino->object_id) {
      if (dst_ino->is_dir()) {
        if (auto r = release_unlinked_dir(*dst_ino, gen, AllocClass::Reclaim); !r) {
          return r;
        }
      } else if (auto r = release_unlinked_inode(*dst_ino, gen, AllocClass::Reclaim); !r) {
        return r;
      }
    }
  }

  if (src_ino->is_dir() && !same_dir) {
    if (old_dir->nlink > 2) {
      old_dir->nlink -= 1;
    }

    dst_parent.nlink += 1;
  }

  if (auto r = remove_dirent(*old_dir, *src_ent, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  if (auto r = insert_dirent(dst_parent, new_name, src_ino->object_id, src_ent->hdr.file_type, gen,
                             AllocClass::Reclaim);
      !r) {
    return r;
  }

  src_ino->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*src_ino, gen, AllocClass::Reclaim); !r) {
    return r;
  }

  (void)m_inode_parent_hint.insert(src_ent->hdr.target_ino, new_dir_ino);
  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_flags(std::uint64_t ino, InodeFlags flags) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (erebus::has_flag(inode->flags, InodeFlags::FsVerity)) {
    if (!erebus::has_flag(flags, InodeFlags::FsVerity) ||
        !erebus::has_flag(flags, InodeFlags::Immutable)) [[unlikely]] {
      return std::unexpected(FsError::Immutable);
    }
  } else if (erebus::has_flag(flags, InodeFlags::FsVerity)) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  inode->flags = flags;
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::chmod(std::uint64_t ino, std::uint32_t mode) noexcept {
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

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  inode->mode = (inode->mode & MODE_TYPE_MASK) | (mode & MODE_PERM_MASK);
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::chown(std::uint64_t ino, std::uint32_t uid,
                                           std::uint32_t gid) noexcept {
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

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (inode->uid != uid) {
    if (auto q = quota_transfer_inode(*inode, uid, gen); !q) {
      return q;
    }
  }

  inode->uid = uid;
  inode->gid = gid;
  inode->ctime_ns = m_rt.now_ns();
  if (auto r = write_inode(*inode, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::utimens(std::uint64_t ino, std::uint64_t atime_ns,
                                             std::uint64_t mtime_ns) noexcept {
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

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t now = m_rt.now_ns();
  if (atime_ns != UTIME_OMIT) {
    inode->atime_ns = (atime_ns == UTIME_NOW) ? now : atime_ns;
  }

  if (mtime_ns != UTIME_OMIT) {
    inode->mtime_ns = (mtime_ns == UTIME_NOW) ? now : mtime_ns;
  }

  inode->ctime_ns = now;
  if (auto r = write_inode(*inode, m_sb.generation + 1, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::link(std::uint64_t dir_ino, std::string_view name,
                                          std::uint64_t target_ino) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (auto v = validate_name(name); !v) {
    return v;
  }

  auto parent = read_inode(dir_ino);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  if (!parent->is_dir()) {
    return std::unexpected(FsError::NotDirectory);
  }

  if (parent->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*parent); !m) {
    return m;
  }

  auto target = read_inode(target_ino);
  if (!target) {
    return std::unexpected(target.error());
  }

  if (target->is_dir()) {
    return std::unexpected(FsError::IsDirectory);
  }

  if (target->nlink == 0) {
    return std::unexpected(FsError::NotFound);
  }

  if (auto m = check_mutable(*target); !m) {
    return m;
  }

  if (target->nlink == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::NoSpace);
  }

  if (auto existing = find_dirent(dir_ino, name); existing) {
    return std::unexpected(FsError::AlreadyExists);
  } else if (existing.error() != FsError::NotFound) {
    return std::unexpected(existing.error());
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  FileType ft = target->is_symlink() ? FileType::Symlink : FileType::Regular;
  if (auto r = insert_dirent(*parent, name, target_ino, ft, gen, AllocClass::User); !r) {
    return r;
  }

  std::uint64_t now = m_rt.now_ns();
  ++target->nlink;
  target->ctime_ns = now;
  parent->mtime_ns = now;
  parent->ctime_ns = now;

  if (auto r = write_inode(*target, gen, AllocClass::User); !r) {
    return r;
  }

  if (auto r = write_inode(*parent, gen, AllocClass::User); !r) {
    return r;
  }

  return tx.commit();
}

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
    while ((count & 1ull) == 0 && depth > 0) {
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

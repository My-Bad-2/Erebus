module erebus.svc.orbis;

import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
using rt::vfs::DirEntry;
using rt::vfs::FsCaps;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Rights;

namespace {
inline constexpr std::uint32_t VALID_INODE_FLAGS_MASK = std::to_underlying(
    orbis::InodeFlags::Hidden | orbis::InodeFlags::System | orbis::InodeFlags::Archive |
    orbis::InodeFlags::Immutable | orbis::InodeFlags::Offline | orbis::InodeFlags::FsVerity);
}  // namespace

Backend::SnapRefEntry* Backend::find_snap_ref(std::uint32_t snap_id) noexcept {
  SnapRefEntry* e = m_snap_refs.lower_bound(
      snap_id,
      [](const SnapRefEntry& item, std::uint32_t id) noexcept { return item.snap_id < id; });
  return (e != nullptr && e->snap_id == snap_id) ? e : nullptr;
}

const Backend::SnapRefEntry* Backend::find_snap_ref(std::uint32_t snap_id) const noexcept {
  const SnapRefEntry* e = m_snap_refs.lower_bound(
      snap_id,
      [](const SnapRefEntry& item, std::uint32_t id) noexcept { return item.snap_id < id; });
  return (e != nullptr && e->snap_id == snap_id) ? e : nullptr;
}

void Backend::clear_snap_refs() noexcept {
  while (SnapRefEntry* e = m_snap_refs.first()) {
    m_snap_refs.erase(*e);
    delete e;
  }
}

sys::Result<void> Backend::open_snapshot_ref(std::uint32_t snap_id) noexcept {
  if (snap_id == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (auto sv = m_vol.stat_snapshot(snap_id); !sv) {
    return std::unexpected(to_sys_error(sv.error()));
  }

  if (SnapRefEntry* e = find_snap_ref(snap_id); e != nullptr) {
    if (e->refcount == std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
      return std::unexpected(sys::Error::QuotaExceeded);
    }

    ++e->refcount;
    return {};
  }

  auto* e = new SnapRefEntry{};
  if (e == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  e->snap_id = snap_id;
  e->refcount = 1;
  m_snap_refs.insert(*e);
  return {};
}

void Backend::close_snapshot_ref(std::uint32_t snap_id) noexcept {
  SnapRefEntry* e = find_snap_ref(snap_id);
  if (e == nullptr) {
    return;
  }

  if (e->refcount <= 1) {
    m_snap_refs.erase(*e);
    delete e;
  } else {
    --e->refcount;
  }
}

std::uint32_t Backend::snap_open_refcount(std::uint32_t snap_id) const noexcept {
  const SnapRefEntry* e = find_snap_ref(snap_id);
  return e != nullptr ? e->refcount : 0;
}

sys::Result<void> Backend::set_attr(std::uint64_t node_id,
                                    const rt::vfs::SetAttrReq& attr) noexcept {
  using rt::vfs::SetAttrMask;
  std::uint64_t ino = to_ino(node_id);

  // Validate inode flags before applying any mutation so invalid flags cannot leave partial state.
  if (rt::vfs::has_flag(attr.mask, SetAttrMask::Flags)) {
    if ((attr.inode_flags & ~VALID_INODE_FLAGS_MASK) != 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidFlags);
    }

    auto st = m_vol.stat(ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    auto requested = static_cast<orbis::InodeFlags>(attr.inode_flags);
    bool had_verity = erebus::has_flag(st->flags, orbis::InodeFlags::FsVerity);
    bool want_verity = erebus::has_flag(requested, orbis::InodeFlags::FsVerity);
    if (!had_verity && want_verity) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (had_verity && (!want_verity || !erebus::has_flag(requested, orbis::InodeFlags::Immutable)))
        [[unlikely]] {
      return std::unexpected(sys::Error::AccessDenied);
    }
  }

  if (rt::vfs::has_flag(attr.mask, SetAttrMask::Mode)) {
    if (auto r = m_vol.chmod(ino, attr.mode & orbis::MODE_PERM_MASK); !r) {
      return std::unexpected(to_sys_error(r.error()));
    }
  }

  if (rt::vfs::has_flag(attr.mask, SetAttrMask::Uid) ||
      rt::vfs::has_flag(attr.mask, SetAttrMask::Gid)) {
    auto st = m_vol.stat(ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    std::uint32_t uid = rt::vfs::has_flag(attr.mask, SetAttrMask::Uid) ? attr.uid : st->uid;
    std::uint32_t gid = rt::vfs::has_flag(attr.mask, SetAttrMask::Gid) ? attr.gid : st->gid;
    if (auto r = m_vol.chown(ino, uid, gid); !r) {
      return std::unexpected(to_sys_error(r.error()));
    }
  }

  if (rt::vfs::has_flag(attr.mask, SetAttrMask::Atime) ||
      rt::vfs::has_flag(attr.mask, SetAttrMask::Mtime)) {
    std::uint64_t atime =
        rt::vfs::has_flag(attr.mask, SetAttrMask::Atime) ? attr.atime_ns : orbis::UTIME_OMIT;
    std::uint64_t mtime =
        rt::vfs::has_flag(attr.mask, SetAttrMask::Mtime) ? attr.mtime_ns : orbis::UTIME_OMIT;
    if (auto r = m_vol.utimens(ino, atime, mtime); !r) {
      return std::unexpected(to_sys_error(r.error()));
    }
  }

  if (rt::vfs::has_flag(attr.mask, SetAttrMask::Flags)) {
    if (auto r = m_vol.set_flags(ino, static_cast<orbis::InodeFlags>(attr.inode_flags)); !r) {
      return std::unexpected(to_sys_error(r.error()));
    }
  }

  return {};
}

sys::Result<void> Backend::link(std::uint64_t old_dir_node_id, std::string_view old_path,
                                std::uint64_t new_dir_node_id, std::string_view new_path) noexcept {
  auto target = resolve_path(old_dir_node_id, old_path);
  if (!target) {
    return std::unexpected(target.error());
  }

  auto dst = resolve_parent(new_dir_node_id, new_path);
  if (!dst) {
    return std::unexpected(dst.error());
  }

  auto r = m_vol.link(dst->first, dst->second, *target);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<void> Backend::symlink(std::uint64_t dir_node_id, std::string_view rel_path,
                                   std::string_view target) noexcept {
  auto parent = resolve_parent(dir_node_id, rel_path);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  auto r = m_vol.symlink(parent->first, parent->second, target);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<std::size_t> Backend::readlink(std::uint64_t dir_node_id, std::string_view rel_path,
                                           std::span<char> out) noexcept {
  auto ino = resolve_path_depth(dir_node_id, rel_path, false, 0);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  auto n = m_vol.readlink(*ino, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
}

sys::Result<void> Backend::fallocate(std::uint64_t node_id, std::uint64_t offset, std::uint64_t len,
                                     std::uint32_t mode) noexcept {
  if (mode != 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  std::uint64_t ino = to_ino(node_id);
  auto r = m_vol.fallocate(ino, offset, len);
  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  invalidate_backing_vmo(ino);
  return {};
}

sys::Result<void> Backend::reflink(std::uint64_t src_node_id, std::uint64_t dst_node_id) noexcept {
  std::uint64_t dst = to_ino(dst_node_id);
  auto r = m_vol.reflink(to_ino(src_node_id), dst);
  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  invalidate_backing_vmo(dst);
  return {};
}

sys::Result<void> Backend::set_xattr(std::uint64_t node_id, std::string_view name,
                                     std::span<const std::byte> value,
                                     std::uint32_t flags) noexcept {
  if (!rt::vfs::is_valid_xattr_flags(flags)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  std::uint64_t ino = to_ino(node_id);
  if (flags != 0) {
    std::array<std::byte, 1> probe{};
    auto existing = m_vol.getxattr(ino, name, probe);
    bool exists = existing.has_value() || existing.error() == orbis::FsError::OutOfBounds;
    if (!exists && existing.error() != orbis::FsError::NotFound) {
      return std::unexpected(to_sys_error(existing.error()));
    }

    if (flags == std::to_underlying(rt::vfs::XattrFlags::Create) && exists) {
      return std::unexpected(sys::Error::InvalidState);
    }

    if (flags == std::to_underlying(rt::vfs::XattrFlags::Replace) && !exists) {
      return std::unexpected(sys::Error::NotFound);
    }
  }

  auto r = m_vol.setxattr(ino, name, value);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<std::size_t> Backend::get_xattr(std::uint64_t node_id, std::string_view name,
                                            std::span<std::byte> out) noexcept {
  auto n = m_vol.getxattr(to_ino(node_id), name, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
}

sys::Result<void> Backend::remove_xattr(std::uint64_t node_id, std::string_view name) noexcept {
  auto r = m_vol.removexattr(to_ino(node_id), name);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<vfs_server::XattrListBatch> Backend::list_xattr(std::uint64_t node_id,
                                                            std::uint32_t cursor,
                                                            std::span<char> out) noexcept {
  vfs_server::XattrListBatch batch{.next_cursor = cursor, .bytes_len = 0, .count = 0, .eof = true};
  std::uint32_t idx = 0;

  auto r = m_vol.listxattr(to_ino(node_id), [&](std::string_view name) noexcept -> bool {
    if (idx < cursor) {
      ++idx;
      return true;
    }

    ++idx;
    std::size_t need = name.size() + 1;
    if (batch.bytes_len + need > out.size() || batch.count == 255) {
      batch.eof = false;
      return false;
    }

    std::memcpy(out.data() + batch.bytes_len, name.data(), name.size());
    out[batch.bytes_len + name.size()] = '\0';
    batch.bytes_len = static_cast<std::uint16_t>(batch.bytes_len + need);
    ++batch.count;
    batch.next_cursor = idx;
    return true;
  });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<void> Backend::set_acl(std::uint64_t node_id,
                                   std::span<const rt::vfs::AclEntry> entries) noexcept {
  std::array<orbis::AclEntry, orbis::MAX_ACL_ENTRIES> stack_buf{};
  std::unique_ptr<orbis::AclEntry[]> heap_buf{};
  std::span<const orbis::AclEntry> converted{};

  if (!entries.empty()) {
    orbis::AclEntry* dst = stack_buf.data();
    if (entries.size() > stack_buf.size()) {
      heap_buf.reset(new orbis::AclEntry[entries.size()]);
      if (!heap_buf) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfMemory);
      }

      dst = heap_buf.get();
    }

    for (std::size_t i = 0; i < entries.size(); ++i) {
      dst[i] = orbis::AclEntry{
          .tag = static_cast<orbis::AclTag>(entries[i].tag),
          .type = static_cast<orbis::AclType>(entries[i].type),
          .flags = entries[i].flags,
          .perms = static_cast<orbis::AclPerm>(entries[i].perms),
          .principal_id = entries[i].principal_id,
          .reserved = entries[i].reserved,
      };
    }

    converted = std::span<const orbis::AclEntry>{dst, entries.size()};
  }

  auto r = m_vol.set_acl(to_ino(node_id), converted);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<std::size_t> Backend::get_acl(std::uint64_t node_id,
                                          std::span<rt::vfs::AclEntry> out) noexcept {
  std::array<orbis::AclEntry, orbis::MAX_ACL_ENTRIES> stack_buf{};
  std::unique_ptr<orbis::AclEntry[]> heap_buf{};
  orbis::AclEntry* buf_ptr = stack_buf.data();
  std::span<orbis::AclEntry> dst{};

  if (!out.empty()) {
    if (out.size() > stack_buf.size()) {
      heap_buf.reset(new orbis::AclEntry[out.size()]);
      if (!heap_buf) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfMemory);
      }

      buf_ptr = heap_buf.get();
    }

    dst = std::span<orbis::AclEntry>{buf_ptr, out.size()};
  }

  auto n = m_vol.get_acl(to_ino(node_id), dst);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  std::size_t copied = std::min<std::size_t>(*n, out.size());
  for (std::size_t i = 0; i < copied; ++i) {
    out[i] = rt::vfs::AclEntry{
        .tag = std::to_underlying(buf_ptr[i].tag),
        .type = std::to_underlying(buf_ptr[i].type),
        .flags = buf_ptr[i].flags,
        .perms = std::to_underlying(buf_ptr[i].perms),
        .principal_id = buf_ptr[i].principal_id,
        .reserved = buf_ptr[i].reserved,
    };
  }

  return *n;
}

sys::Result<void> Backend::remove_acl(std::uint64_t node_id) noexcept {
  auto r = m_vol.remove_acl(to_ino(node_id));
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<std::uint32_t> Backend::create_snapshot(std::string_view name,
                                                    std::uint32_t parent_snap_id) noexcept {
  auto id = m_vol.create_snapshot(name, parent_snap_id);
  return id ? sys::Result<std::uint32_t>{*id} : std::unexpected(to_sys_error(id.error()));
}

sys::Result<void> Backend::delete_snapshot(std::uint32_t snap_id) noexcept {
  if (snap_open_refcount(snap_id) > 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  auto r = m_vol.delete_snapshot(snap_id);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<rt::vfs::SnapshotInfo> Backend::stat_snapshot(std::uint32_t snap_id) noexcept {
  auto sv = m_vol.stat_snapshot(snap_id);
  if (!sv) {
    return std::unexpected(to_sys_error(sv.error()));
  }

  rt::vfs::SnapshotInfo info{
      .snap_id = sv->snap_id,
      .parent_snap_id = sv->parent_snap_id,
      .created_gen = sv->created_gen,
      .created_ns = sv->created_ns,
      .flags = sv->flags,
      .name_len = static_cast<std::uint32_t>(
          std::min<std::size_t>(sv->name_len, rt::vfs::MAX_SNAPSHOT_NAME)),
  };
  if (info.name_len > 0) {
    std::memcpy(info.name.data(), sv->name.data(), info.name_len);
  }

  return info;
}

sys::Result<vfs_server::SnapshotListBatch> Backend::list_snapshots(
    std::uint32_t start_snap_id, std::span<rt::vfs::SnapshotInfo> out) noexcept {
  vfs_server::SnapshotListBatch batch{.next_snap_id = start_snap_id, .count = 0, .eof = true};

  auto r = m_vol.list_snapshots([&](const orbis::SnapshotView& sv) noexcept -> bool {
    if (sv.snap_id < start_snap_id) {
      return true;
    }

    if (batch.count >= out.size()) {
      batch.eof = false;
      return false;
    }

    rt::vfs::SnapshotInfo& dst = out[batch.count++];
    dst = rt::vfs::SnapshotInfo{
        .snap_id = sv.snap_id,
        .parent_snap_id = sv.parent_snap_id,
        .created_gen = sv.created_gen,
        .created_ns = sv.created_ns,
        .flags = sv.flags,
        .name_len = static_cast<std::uint32_t>(
            std::min<std::size_t>(sv.name.size(), rt::vfs::MAX_SNAPSHOT_NAME)),
    };
    if (dst.name_len > 0) {
      std::memcpy(dst.name.data(), sv.name.data(), dst.name_len);
    }

    batch.next_snap_id =
        (sv.snap_id == std::numeric_limits<std::uint32_t>::max()) ? sv.snap_id : (sv.snap_id + 1);
    return true;
  });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<std::uint64_t> Backend::resolve_path_in_snapshot_depth(std::uint32_t snap_id,
                                                                   std::uint64_t dir_node_id,
                                                                   std::string_view rel_path,
                                                                   bool follow_last,
                                                                   std::uint32_t depth) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t cur = to_ino(dir_node_id);
  if (rel_path == "/") {
    auto st = m_vol.stat_in_snapshot(snap_id, cur);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    if (!st->is_dir()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    return cur;
  }

  std::size_t pos = 1;
  while (pos < rel_path.size()) {
    std::size_t slash = rel_path.find('/', pos);
    bool is_last = (slash == std::string_view::npos);
    std::string_view comp = is_last ? rel_path.substr(pos) : rel_path.substr(pos, slash - pos);

    auto next = m_vol.lookup_in_snapshot(snap_id, cur, comp);
    if (!next) {
      return std::unexpected(to_sys_error(next.error()));
    }

    if (!is_last || follow_last) {
      auto st = m_vol.stat_in_snapshot(snap_id, *next);
      if (!st) {
        return std::unexpected(to_sys_error(st.error()));
      }

      if (st->is_symlink()) {
        if (depth >= MAX_SYMLINK_DEPTH) [[unlikely]] {
          return std::unexpected(sys::Error::InvalidState);
        }

        std::array<char, rt::vfs::MAX_PATH> target_buf{};
        auto n = m_vol.readlink_in_snapshot(snap_id, *next, target_buf);
        if (!n) {
          return std::unexpected(to_sys_error(n.error()));
        }

        std::string_view target{target_buf.data(), *n};
        bool is_abs = target.starts_with('/');
        std::uint64_t base_dir = is_abs ? orbis::ROOT_INODE_ID : cur;

        std::array<char, rt::vfs::MAX_PATH + 1> abs_buf{};
        std::string_view raw_target = target;
        if (!is_abs) {
          if (target.size() > rt::vfs::MAX_PATH) [[unlikely]] {
            return std::unexpected(sys::Error::InvalidArgument);
          }

          abs_buf[0] = '/';
          std::memcpy(abs_buf.data() + 1, target.data(), target.size());
          raw_target = std::string_view{abs_buf.data(), target.size() + 1};
        }

        std::array<char, rt::vfs::MAX_PATH> canon_buf{};
        auto canon_len = rt::vfs::canonicalize_path(raw_target, canon_buf);
        if (!canon_len) {
          return std::unexpected(canon_len.error());
        }

        auto resolved = resolve_path_in_snapshot_depth(
            snap_id, base_dir, std::string_view{canon_buf.data(), *canon_len}, true, depth + 1);
        if (!resolved) {
          return std::unexpected(resolved.error());
        }

        cur = *resolved;
      } else {
        cur = *next;
      }
    } else {
      cur = *next;
    }

    if (is_last) {
      break;
    }

    pos = slash + 1;
  }

  return cur;
}

sys::Result<std::uint64_t> Backend::resolve_in_snapshot(std::uint32_t snap_id,
                                                        std::uint64_t dir_node_id,
                                                        std::string_view rel_path,
                                                        bool follow_last) noexcept {
  return resolve_path_in_snapshot_depth(snap_id, dir_node_id, rel_path, follow_last, 0);
}

sys::Result<rt::vfs::Stat> Backend::stat_in_snapshot(std::uint32_t snap_id,
                                                     std::string_view rel_path) noexcept {
  return stat_path_in_snapshot(snap_id, 0, rel_path);
}

sys::Result<std::size_t> Backend::read_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id,
                                                   std::uint64_t offset,
                                                   std::span<std::byte> out) noexcept {
  auto n = m_vol.read_in_snapshot(snap_id, to_ino(node_id), offset, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
}

sys::Result<vfs_server::BackendOpenResult> Backend::open_in_snapshot(
    std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  auto ino = resolve_path_in_snapshot_depth(snap_id, dir_node_id, rel_path, true, 0);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  auto st = m_vol.stat_in_snapshot(snap_id, *ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (auto ref = open_snapshot_ref(snap_id); !ref) {
    return std::unexpected(ref.error());
  }

  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = *ino,
      .stat = make_stat(*st),
  };
}

void Backend::close_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id) noexcept {
  (void)node_id;
  close_snapshot_ref(snap_id);
}

sys::Result<rt::vfs::Stat> Backend::stat_node_in_snapshot(std::uint32_t snap_id,
                                                          std::uint64_t node_id) noexcept {
  auto st = m_vol.stat_in_snapshot(snap_id, to_ino(node_id));
  return st ? sys::Result<rt::vfs::Stat>{make_stat(*st)}
            : std::unexpected(to_sys_error(st.error()));
}

sys::Result<rt::vfs::Stat> Backend::stat_path_in_snapshot(std::uint32_t snap_id,
                                                          std::uint64_t dir_node_id,
                                                          std::string_view rel_path) noexcept {
  auto ino = resolve_path_in_snapshot_depth(snap_id, dir_node_id, rel_path, true, 0);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  return stat_node_in_snapshot(snap_id, *ino);
}

sys::Result<vfs_server::ReadDirBatch> Backend::readdir_in_snapshot(
    std::uint32_t snap_id, std::uint64_t dir_node_id, std::uint64_t cursor,
    std::span<DirEntry> out) noexcept {
  std::uint64_t ino = to_ino(dir_node_id);
  vfs_server::ReadDirBatch batch{.next_cursor = cursor, .count = 0, .eof = true};

  auto r =
      m_vol.readdir_in_snapshot(snap_id, ino, cursor, [&](const orbis::DirEntryView& ent) noexcept {
        if (batch.count >= out.size()) {
          batch.eof = false;
          return false;
        }

        DirEntry& dst = out[batch.count++];
        dst = DirEntry{};
        dst.node_id = ent.ino;
        dst.kind = to_node_kind(ent.file_type);

        std::size_t n = std::min(ent.name.size(), rt::vfs::MAX_NAME);
        dst.name_len = static_cast<std::uint8_t>(n);
        if (n != 0) {
          std::memcpy(dst.name.data(), ent.name.data(), n);
        }

        batch.next_cursor = (ent.dir_seq == std::numeric_limits<std::uint64_t>::max())
                                ? ent.dir_seq
                                : (ent.dir_seq + 1);
        return true;
      });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<std::size_t> Backend::readlink_in_snapshot(std::uint32_t snap_id,
                                                       std::uint64_t dir_node_id,
                                                       std::string_view rel_path,
                                                       std::span<char> out) noexcept {
  auto ino = resolve_path_in_snapshot_depth(snap_id, dir_node_id, rel_path, false, 0);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  auto n = m_vol.readlink_in_snapshot(snap_id, *ino, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
}

sys::Result<std::size_t> Backend::get_xattr_in_snapshot(std::uint32_t snap_id,
                                                        std::uint64_t node_id,
                                                        std::string_view name,
                                                        std::span<std::byte> out) noexcept {
  auto n = m_vol.getxattr_in_snapshot(snap_id, to_ino(node_id), name, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
}

sys::Result<vfs_server::XattrListBatch> Backend::list_xattr_in_snapshot(
    std::uint32_t snap_id, std::uint64_t node_id, std::uint32_t cursor,
    std::span<char> out) noexcept {
  vfs_server::XattrListBatch batch{.next_cursor = cursor, .bytes_len = 0, .count = 0, .eof = true};
  std::uint32_t idx = 0;

  auto r =
      m_vol.listxattr_in_snapshot(snap_id, to_ino(node_id), [&](std::string_view name) noexcept {
        if (idx < cursor) {
          ++idx;
          return true;
        }

        ++idx;
        std::size_t need = name.size() + 1;
        if (batch.bytes_len + need > out.size() || batch.count == 255) {
          batch.eof = false;
          return false;
        }

        std::memcpy(out.data() + batch.bytes_len, name.data(), name.size());
        out[batch.bytes_len + name.size()] = '\0';
        batch.bytes_len = static_cast<std::uint16_t>(batch.bytes_len + need);
        ++batch.count;
        batch.next_cursor = idx;
        return true;
      });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<std::size_t> Backend::get_acl_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id,
                                                      std::span<rt::vfs::AclEntry> out) noexcept {
  std::array<orbis::AclEntry, orbis::MAX_ACL_ENTRIES> stack_buf{};
  std::unique_ptr<orbis::AclEntry[]> heap_buf{};
  orbis::AclEntry* buf_ptr = stack_buf.data();
  std::span<orbis::AclEntry> dst{};

  if (!out.empty()) {
    if (out.size() > stack_buf.size()) {
      heap_buf.reset(new orbis::AclEntry[out.size()]);
      if (!heap_buf) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfMemory);
      }

      buf_ptr = heap_buf.get();
    }

    dst = std::span<orbis::AclEntry>{buf_ptr, out.size()};
  }

  auto n = m_vol.get_acl_in_snapshot(snap_id, to_ino(node_id), dst);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  std::size_t copied = std::min<std::size_t>(*n, out.size());
  for (std::size_t i = 0; i < copied; ++i) {
    out[i] = rt::vfs::AclEntry{
        .tag = std::to_underlying(buf_ptr[i].tag),
        .type = std::to_underlying(buf_ptr[i].type),
        .flags = buf_ptr[i].flags,
        .perms = std::to_underlying(buf_ptr[i].perms),
        .principal_id = buf_ptr[i].principal_id,
        .reserved = buf_ptr[i].reserved,
    };
  }

  return *n;
}

sys::Result<rt::vfs::BackingVmo> Backend::get_backing_vmo_in_snapshot(std::uint32_t snap_id,
                                                                      std::uint64_t node_id,
                                                                      Rights rights) noexcept {
  if (rt::vfs::has_right(rights, Rights::Write)) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  std::uint64_t ino = to_ino(node_id);
  auto st = m_vol.stat_in_snapshot(snap_id, ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (!st->is_reg()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t min_bytes = std::max<std::uint64_t>(st->size, sys::PAGE_SIZE);
  auto aligned = ulib::maths::align_up_checked(min_bytes, std::uint64_t{sys::PAGE_SIZE});
  if (!aligned || *aligned == 0) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  std::size_t pages = static_cast<std::size_t>(*aligned / sys::PAGE_SIZE);
  auto vmo = sys::cap::create_vmo(pages * sys::PAGE_SIZE);
  if (!vmo) {
    return std::unexpected(vmo.error());
  }

  rt::UniqueCap vmo_guard{*vmo};
  auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, pages);
  if (!mapped) {
    return std::unexpected(mapped.error());
  }

  auto* base = static_cast<std::byte*>(*mapped);
  std::uint64_t off = 0;
  while (off < st->size) {
    auto n = m_vol.read_in_snapshot(
        snap_id, ino, off,
        std::span<std::byte>{base + off, static_cast<std::size_t>(st->size - off)});
    if (!n) {
      (void)sys::mem::unmap(base);
      return std::unexpected(to_sys_error(n.error()));
    }

    if (*n == 0) {
      break;
    }

    off += *n;
  }

  std::size_t total_bytes = pages * sys::PAGE_SIZE;
  if (off < total_bytes) {
    std::memset(base + off, 0, total_bytes - static_cast<std::size_t>(off));
  }

  (void)sys::mem::unmap(base);

  sys::CapRights cap_rights = sys::CapRights::None;
  if (rt::vfs::has_right(rights, Rights::Read)) {
    cap_rights = cap_rights | sys::CapRights::Read;
  }

  if (rt::vfs::has_right(rights, Rights::Execute)) {
    cap_rights = cap_rights | sys::CapRights::Execute;
  }

  auto derived = sys::mem::derive_object(*vmo, 0, pages, cap_rights);
  if (!derived) {
    return std::unexpected(derived.error());
  }

  return rt::vfs::BackingVmo{
      .vmo = *derived,
      .file_size = st->size,
      .vmo_pages = pages,
  };
}

sys::Result<std::uint64_t> Backend::tx_begin(std::uint64_t owner_badge) noexcept {
  auto tx = m_vol.tx_begin(owner_badge);
  return tx ? sys::Result<std::uint64_t>{*tx} : std::unexpected(to_sys_error(tx.error()));
}

sys::Result<void> Backend::tx_stage_write(std::uint64_t owner_badge, std::uint64_t tx_id,
                                          std::uint64_t node_id, std::uint64_t offset,
                                          std::span<const std::byte> data) noexcept {
  auto r = m_vol.tx_stage_write(owner_badge, tx_id, to_ino(node_id), offset, data);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<void> Backend::tx_stage_rename(std::uint64_t owner_badge, std::uint64_t tx_id,
                                           std::uint64_t old_dir_node_id, std::string_view old_path,
                                           std::uint64_t new_dir_node_id,
                                           std::string_view new_path) noexcept {
  auto old_p = resolve_parent(old_dir_node_id, old_path);
  if (!old_p) {
    return std::unexpected(old_p.error());
  }

  auto new_p = resolve_parent(new_dir_node_id, new_path);
  if (!new_p) {
    return std::unexpected(new_p.error());
  }

  auto r = m_vol.tx_stage_rename(owner_badge, tx_id, old_p->first, old_p->second, new_p->first,
                                 new_p->second);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<void> Backend::tx_stage_unlink(std::uint64_t owner_badge, std::uint64_t tx_id,
                                           std::uint64_t dir_node_id,
                                           std::string_view rel_path) noexcept {
  auto parent = resolve_parent(dir_node_id, rel_path);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  auto r = m_vol.tx_stage_unlink(owner_badge, tx_id, parent->first, parent->second);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<void> Backend::tx_commit(std::uint64_t owner_badge, std::uint64_t tx_id) noexcept {
  auto r = m_vol.tx_commit(owner_badge, tx_id);
  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  // A committed transaction may have written to any open file; drop cached RO VMOs cleanly.
  clear_backing_vmos();
  return {};
}

sys::Result<void> Backend::tx_abort(std::uint64_t owner_badge, std::uint64_t tx_id) noexcept {
  auto r = m_vol.tx_abort(owner_badge, tx_id);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

// SnapshotBackend: strictly read-only FsBackend pinned to m_snap_id.
rt::vfs::FsInfoReply SnapshotBackend::info() const noexcept {
  FsCaps caps =
      FsCaps::ReadOnly | FsCaps::BackingVmo | FsCaps::Symlink | FsCaps::Xattr | FsCaps::Acl;
  auto stats = m_parent.volume().statfs();
  return rt::vfs::FsInfoReply{
      .caps = caps,
      .block_size = orbis::BLOCK_SIZE,
      .total_blocks = stats ? stats->total_blocks : 0,
      .free_blocks = 0,
  };
}

sys::Result<vfs_server::BackendOpenResult> SnapshotBackend::open(std::uint64_t dir_node_id,
                                                                 std::string_view rel_path,
                                                                 Rights rights,
                                                                 OpenDisposition disposition,
                                                                 std::uint32_t mode) noexcept {
  (void)mode;
  constexpr Rights SNAP_ALLOWED = Rights::Read | Rights::Execute | Rights::Stat | Rights::Traverse;
  if (disposition != OpenDisposition::OpenExisting || !rt::vfs::is_subset(rights, SNAP_ALLOWED))
      [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  return m_parent.open_in_snapshot(m_snap_id, dir_node_id, rel_path);
}

void SnapshotBackend::close(std::uint64_t node_id) noexcept {
  m_parent.close_in_snapshot(m_snap_id, node_id);
}

sys::Result<std::uint64_t> SnapshotBackend::lookup_node(std::uint64_t dir_node_id,
                                                        std::string_view rel_path) noexcept {
  return m_parent.resolve_in_snapshot(m_snap_id, dir_node_id, rel_path, true);
}

sys::Result<std::uint64_t> SnapshotBackend::lookup_link_node(std::uint64_t dir_node_id,
                                                             std::string_view rel_path) noexcept {
  return m_parent.resolve_in_snapshot(m_snap_id, dir_node_id, rel_path, false);
}

sys::Result<rt::vfs::Stat> SnapshotBackend::stat_node(std::uint64_t node_id) noexcept {
  return m_parent.stat_node_in_snapshot(m_snap_id, node_id);
}

sys::Result<rt::vfs::Stat> SnapshotBackend::stat_path(std::uint64_t dir_node_id,
                                                      std::string_view rel_path) noexcept {
  return m_parent.stat_path_in_snapshot(m_snap_id, dir_node_id, rel_path);
}

sys::Result<std::size_t> SnapshotBackend::read(std::uint64_t node_id, std::uint64_t offset,
                                               std::span<std::byte> out) noexcept {
  return m_parent.read_in_snapshot(m_snap_id, node_id, offset, out);
}

sys::Result<vfs_server::ReadDirBatch> SnapshotBackend::readdir(std::uint64_t dir_node_id,
                                                               std::uint64_t cursor,
                                                               std::span<DirEntry> out) noexcept {
  return m_parent.readdir_in_snapshot(m_snap_id, dir_node_id, cursor, out);
}

sys::Result<rt::vfs::BackingVmo> SnapshotBackend::get_backing_vmo(std::uint64_t node_id,
                                                                  Rights rights) noexcept {
  return m_parent.get_backing_vmo_in_snapshot(m_snap_id, node_id, rights);
}

sys::Result<std::size_t> SnapshotBackend::readlink(std::uint64_t dir_node_id,
                                                   std::string_view rel_path,
                                                   std::span<char> out) noexcept {
  return m_parent.readlink_in_snapshot(m_snap_id, dir_node_id, rel_path, out);
}

sys::Result<std::size_t> SnapshotBackend::get_xattr(std::uint64_t node_id, std::string_view name,
                                                    std::span<std::byte> out) noexcept {
  return m_parent.get_xattr_in_snapshot(m_snap_id, node_id, name, out);
}

sys::Result<vfs_server::XattrListBatch> SnapshotBackend::list_xattr(std::uint64_t node_id,
                                                                    std::uint32_t cursor,
                                                                    std::span<char> out) noexcept {
  return m_parent.list_xattr_in_snapshot(m_snap_id, node_id, cursor, out);
}

sys::Result<std::size_t> SnapshotBackend::get_acl(std::uint64_t node_id,
                                                  std::span<rt::vfs::AclEntry> out) noexcept {
  return m_parent.get_acl_in_snapshot(m_snap_id, node_id, out);
}
}  // namespace user::orbis_srv

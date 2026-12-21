module erebus.svc.orbis;

import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
using rt::vfs::DirEntry;
using rt::vfs::FsCaps;
using rt::vfs::IoFlags;
using rt::vfs::NodeKind;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Rights;
using rt::vfs::Stat;

constexpr sys::Error Backend::to_sys_error(orbis::FsError err) noexcept {
  switch (err) {
    case orbis::FsError::Ok:
      return sys::Error::Success;
    case orbis::FsError::IoError:
    case orbis::FsError::CorruptSuperblock:
    case orbis::FsError::CorruptNode:
    case orbis::FsError::CorruptWal:
    case orbis::FsError::ChecksumMismatch:
      return sys::Error::HardwareError;
    case orbis::FsError::IncompatibleFeature:
    case orbis::FsError::Unsupported:
      return sys::Error::NotImplemented;
    case orbis::FsError::ReadOnlyVolume:
    case orbis::FsError::Immutable:
      return sys::Error::AccessDenied;
    case orbis::FsError::NotFound:
      return sys::Error::NotFound;
    case orbis::FsError::AlreadyExists:
    case orbis::FsError::DirectoryNotEmpty:
      return sys::Error::InvalidState;
    case orbis::FsError::NotDirectory:
    case orbis::FsError::IsDirectory:
    case orbis::FsError::InvalidArgument:
    case orbis::FsError::NameTooLong:
      return sys::Error::InvalidArgument;
    case orbis::FsError::NoSpace:
      return sys::Error::QuotaExceeded;
    case orbis::FsError::OutOfMemory:
      return sys::Error::OutOfMemory;
    case orbis::FsError::OutOfBounds:
      return sys::Error::OutOfBounds;
  }

  return sys::Error::HardwareError;
}

constexpr NodeKind Backend::to_node_kind(orbis::FileType ft) noexcept {
  switch (ft) {
    case orbis::FileType::Regular:
      return NodeKind::Regular;
    case orbis::FileType::Directory:
      return NodeKind::Directory;
    case orbis::FileType::Symlink:
      return NodeKind::Symlink;
    case orbis::FileType::Unknown:
      break;
  }

  return NodeKind::Unknown;
}

constexpr Stat Backend::make_stat(const orbis::InodeVal& ino) noexcept {
  NodeKind kind = NodeKind::Unknown;
  if (ino.is_dir()) {
    kind = NodeKind::Directory;
  } else if (ino.is_reg()) {
    kind = NodeKind::Regular;
  } else if (ino.is_symlink()) {
    kind = NodeKind::Symlink;
  }

  return Stat{
      .node_id = ino.object_id,
      .size = ino.size,
      .blocks = ino.blocks,
      .ctime_ns = ino.ctime_ns,
      .mtime_ns = ino.mtime_ns,
      .atime_ns = ino.atime_ns,
      .block_size = orbis::BLOCK_SIZE,
      .nlink = ino.nlink,
      .mode = ino.mode & orbis::MODE_PERM_MASK,
      .kind = kind,
  };
}

Backend::BackingVmoEntry* Backend::find_backing_vmo(std::uint64_t ino) noexcept {
  BackingVmoEntry* e = m_backing_vmos.lower_bound(
      ino, [](const BackingVmoEntry& entry, std::uint64_t k) noexcept { return entry.ino < k; });
  return (e != nullptr && e->ino == ino) ? e : nullptr;
}

void Backend::invalidate_backing_vmo(std::uint64_t ino) noexcept {
  if (BackingVmoEntry* e = find_backing_vmo(ino); e != nullptr) {
    m_backing_vmos.erase(*e);
    if (!e->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, e->vmo);
    }

    delete e;
  }
}

void Backend::clear_backing_vmos() noexcept {
  while (BackingVmoEntry* e = m_backing_vmos.first()) {
    m_backing_vmos.erase(*e);
    if (!e->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, e->vmo);
    }

    delete e;
  }
}

sys::Result<std::uint64_t> Backend::resolve_path_depth(std::uint64_t dir_node_id,
                                                       std::string_view rel_path, bool follow_last,
                                                       std::uint32_t depth) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t cur = to_ino(dir_node_id);
  if (rel_path == "/") {
    auto st = m_vol.stat(cur);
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

    auto next = m_vol.lookup(cur, comp);
    if (!next) {
      return std::unexpected(to_sys_error(next.error()));
    }

    if (!is_last || follow_last) {
      auto st = m_vol.stat(*next);
      if (!st) {
        return std::unexpected(to_sys_error(st.error()));
      }

      if (st->is_symlink()) {
        if (depth >= MAX_SYMLINK_DEPTH) [[unlikely]] {
          return std::unexpected(sys::Error::InvalidState);
        }

        std::array<char, rt::vfs::MAX_PATH> target_buf{};
        auto n = m_vol.readlink(*next, target_buf);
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

        auto resolved = resolve_path_depth(base_dir, std::string_view{canon_buf.data(), *canon_len},
                                           true, depth + 1);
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

sys::Result<std::uint64_t> Backend::resolve_path(std::uint64_t dir_node_id,
                                                 std::string_view rel_path) noexcept {
  return resolve_path_depth(dir_node_id, rel_path, true, 0);
}

sys::Result<std::pair<std::uint64_t, std::string_view>> Backend::resolve_parent(
    std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path) || rel_path == "/") [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto [parent_path, leaf] = rt::vfs::split_parent_leaf(rel_path);
  if (leaf.empty()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto parent_ino = resolve_path(dir_node_id, parent_path);
  if (!parent_ino) {
    return std::unexpected(parent_ino.error());
  }

  return std::pair{*parent_ino, leaf};
}

rt::vfs::FsInfoReply Backend::info() const noexcept {
  FsCaps caps = FsCaps::BackingVmo | FsCaps::Sync | FsCaps::Rename | FsCaps::Symlink |
                FsCaps::HardLink | FsCaps::Xattr | FsCaps::Acl | FsCaps::Fallocate |
                FsCaps::Reflink | FsCaps::Snapshot | FsCaps::Transaction;

  auto stats = m_vol.statfs();
  if (!stats) {
    return rt::vfs::FsInfoReply{
        .caps = caps | (m_vol.is_read_only() ? FsCaps::ReadOnly : FsCaps::None),
        .block_size = orbis::BLOCK_SIZE,
        .total_blocks = 0,
        .free_blocks = 0,
    };
  }

  if (stats->read_only) {
    caps = caps | FsCaps::ReadOnly;
  }

  return rt::vfs::FsInfoReply{
      .caps = caps,
      .block_size = orbis::BLOCK_SIZE,
      .total_blocks = stats->total_blocks,
      .free_blocks = stats->user_free_blocks,
  };
}

sys::Result<vfs_server::BackendOpenResult> Backend::open(std::uint64_t dir_node_id,
                                                         std::string_view rel_path, Rights rights,
                                                         OpenDisposition disposition,
                                                         std::uint32_t mode) noexcept {
  (void)rights;
  if (!rt::vfs::is_valid_disposition(disposition)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (rel_path == "/") {
    if (disposition == OpenDisposition::CreateNew ||
        disposition == OpenDisposition::TruncateExisting) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    std::uint64_t ino = to_ino(dir_node_id);
    auto st = m_vol.stat(ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    if (!st->is_dir()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (auto opened = m_vol.open_inode(ino); !opened) {
      return std::unexpected(to_sys_error(opened.error()));
    }

    return vfs_server::BackendOpenResult{
        .status = OpenStatus::Opened,
        .node_id = ino,
        .stat = make_stat(*st),
    };
  }

  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  auto existing = m_vol.lookup(parent_ino, leaf);

  std::uint64_t target_ino = 0;
  bool created_new = false;
  bool do_truncate = false;

  if (existing) {
    if (disposition == OpenDisposition::CreateNew) {
      return std::unexpected(sys::Error::InvalidState);
    }

    target_ino = *existing;
    if (disposition == OpenDisposition::TruncateExisting) {
      auto st = m_vol.stat(target_ino);
      if (!st) {
        return std::unexpected(to_sys_error(st.error()));
      }

      if (!st->is_reg()) {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      do_truncate = true;
    }
  } else {
    if (existing.error() != orbis::FsError::NotFound) {
      return std::unexpected(to_sys_error(existing.error()));
    }

    if (disposition == OpenDisposition::OpenExisting ||
        disposition == OpenDisposition::TruncateExisting) {
      return std::unexpected(sys::Error::NotFound);
    }

    auto created = m_vol.create_file(parent_ino, leaf, mode & orbis::MODE_PERM_MASK);
    if (!created) {
      return std::unexpected(to_sys_error(created.error()));
    }

    target_ino = *created;
    created_new = true;
  }

  // Acquire the open reference before truncating so an OOM in open_inode never wipes existing data.
  if (auto opened = m_vol.open_inode(target_ino); !opened) {
    if (created_new) {
      (void)m_vol.unlink(parent_ino, leaf);
    }

    return std::unexpected(to_sys_error(opened.error()));
  }

  if (do_truncate) {
    if (auto tr = m_vol.truncate(target_ino, 0); !tr) {
      (void)m_vol.close_inode(target_ino);
      return std::unexpected(to_sys_error(tr.error()));
    }
  }

  auto st = m_vol.stat(target_ino);
  if (!st) {
    (void)m_vol.close_inode(target_ino);
    if (created_new) {
      (void)m_vol.unlink(parent_ino, leaf);
    }

    return std::unexpected(to_sys_error(st.error()));
  }

  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = target_ino,
      .stat = make_stat(*st),
  };
}

void Backend::close(std::uint64_t node_id) noexcept {
  std::uint64_t ino = to_ino(node_id);
  if (auto res = m_vol.close_inode(ino); !res) [[unlikely]] {
    rt::log::warn("close_inode({}) failed (fs_err={})", ino, static_cast<unsigned>(res.error()));
  }

  if (m_vol.open_refcount(ino) == 0) {
    invalidate_backing_vmo(ino);
  }
}

sys::Result<std::uint64_t> Backend::lookup_node(std::uint64_t dir_node_id,
                                                std::string_view rel_path) noexcept {
  return resolve_path(dir_node_id, rel_path);
}

sys::Result<Stat> Backend::stat_node(std::uint64_t node_id) noexcept {
  auto st = m_vol.stat(to_ino(node_id));
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  return make_stat(*st);
}

sys::Result<Stat> Backend::stat_path(std::uint64_t dir_node_id,
                                     std::string_view rel_path) noexcept {
  auto ino = resolve_path(dir_node_id, rel_path);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  return stat_node(*ino);
}

sys::Result<std::size_t> Backend::read(std::uint64_t node_id, std::uint64_t offset,
                                       std::span<std::byte> out) noexcept {
  auto n = m_vol.read(to_ino(node_id), offset, out);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  return *n;
}

sys::Result<std::size_t> Backend::write(std::uint64_t node_id, std::uint64_t offset,
                                        std::span<const std::byte> in, IoFlags flags) noexcept {
  if (!rt::vfs::is_valid_io_flags(flags)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (m_vol.is_read_only()) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  std::uint64_t ino = to_ino(node_id);
  if (rt::vfs::has_flag(flags, IoFlags::Append)) {
    auto st = m_vol.stat(ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    if (!st->is_reg()) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    offset = st->size;
  }

  auto written = m_vol.write(ino, offset, in);
  if (!written) {
    return std::unexpected(to_sys_error(written.error()));
  }

  invalidate_backing_vmo(ino);

  if (rt::vfs::has_flag(flags, IoFlags::Sync)) {
    if (auto synced = m_vol.fsync_inode(ino); !synced) {
      return std::unexpected(to_sys_error(synced.error()));
    }
  }

  return *written;
}

sys::Result<void> Backend::truncate(std::uint64_t node_id, std::uint64_t new_size) noexcept {
  auto r = m_vol.truncate(to_ino(node_id), new_size);
  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  invalidate_backing_vmo(to_ino(node_id));
  return {};
}

sys::Result<vfs_server::ReadDirBatch> Backend::readdir(std::uint64_t dir_node_id,
                                                       std::uint64_t cursor,
                                                       std::span<DirEntry> out) noexcept {
  std::uint64_t ino = to_ino(dir_node_id);
  vfs_server::ReadDirBatch batch{
      .next_cursor = cursor,
      .count = 0,
      .eof = true,
  };

  auto r = m_vol.readdir(ino, cursor, [&](const orbis::DirEntryView& ent) noexcept {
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

sys::Result<void> Backend::mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                                 std::uint32_t mode) noexcept {
  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  auto created = m_vol.mkdir(parent_ino, leaf, mode & orbis::MODE_PERM_MASK);
  if (!created) {
    return std::unexpected(to_sys_error(created.error()));
  }

  return {};
}

sys::Result<void> Backend::unlink(std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  auto target = m_vol.lookup(parent_ino, leaf);
  if (!target) {
    return std::unexpected(to_sys_error(target.error()));
  }

  auto st = m_vol.stat(*target);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  auto res = st->is_dir() ? m_vol.rmdir(parent_ino, leaf) : m_vol.unlink(parent_ino, leaf);
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<void> Backend::rename(std::uint64_t old_dir_node_id, std::string_view old_path,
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

  auto [old_parent, old_leaf] = *old_p;
  auto [new_parent, new_leaf] = *new_p;

  auto res = m_vol.rename(old_parent, old_leaf, new_parent, new_leaf);
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<void> Backend::sync(std::uint64_t node_id) noexcept {
  if (m_vol.is_read_only()) {
    if (node_id != 0) {
      return {};
    }

    return std::unexpected(sys::Error::AccessDenied);
  }

  auto res = (node_id == 0) ? m_vol.sync() : m_vol.fsync_inode(to_ino(node_id));
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<rt::vfs::BackingVmo> Backend::get_backing_vmo(std::uint64_t node_id,
                                                          Rights rights) noexcept {
  // Writable mmap requires external-pager dirty writeback (R6); serve Read/Execute directly.
  if (rt::vfs::has_right(rights, Rights::Write)) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  std::uint64_t ino = to_ino(node_id);
  auto st = m_vol.stat(ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (!st->is_reg()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  BackingVmoEntry* entry = find_backing_vmo(ino);
  if (entry != nullptr && entry->file_size != st->size) {
    invalidate_backing_vmo(ino);
    entry = nullptr;
  }

  if (entry == nullptr) {
    std::uint64_t min_bytes = std::max<std::uint64_t>(st->size, sys::PAGE_SIZE);
    std::size_t pages =
        static_cast<std::size_t>(ulib::maths::align_up(min_bytes, sys::PAGE_SIZE) / sys::PAGE_SIZE);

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
      auto n = m_vol.read(
          ino, off, std::span<std::byte>{base + off, static_cast<std::size_t>(st->size - off)});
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

    auto* slot = new (std::nothrow) BackingVmoEntry{};
    if (slot == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    slot->ino = ino;
    slot->vmo = vmo_guard.release();
    slot->file_size = st->size;
    slot->vmo_pages = pages;
    m_backing_vmos.insert(*slot);
    entry = slot;
  }

  sys::CapRights cap_rights = sys::CapRights::None;
  if (rt::vfs::has_right(rights, Rights::Read)) {
    cap_rights = cap_rights | sys::CapRights::Read;
  }

  if (rt::vfs::has_right(rights, Rights::Execute)) {
    cap_rights = cap_rights | sys::CapRights::Execute;
  }

  auto derived = sys::mem::derive_object(entry->vmo, 0, entry->vmo_pages, cap_rights);
  if (!derived) {
    return std::unexpected(derived.error());
  }

  return rt::vfs::BackingVmo{
      .vmo = *derived,
      .file_size = entry->file_size,
      .vmo_pages = entry->vmo_pages,
  };
}

sys::Result<void> Backend::set_attr(std::uint64_t node_id,
                                    const rt::vfs::SetAttrReq& attr) noexcept {
  using rt::vfs::SetAttrMask;
  std::uint64_t ino = to_ino(node_id);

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
  (void)flags;
  auto r = m_vol.setxattr(to_ino(node_id), name, value);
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
    if (idx++ < cursor) {
      return true;
    }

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
  std::unique_ptr<orbis::AclEntry[]> tmp{};
  std::span<const orbis::AclEntry> converted{};
  if (!entries.empty()) {
    tmp.reset(new (std::nothrow) orbis::AclEntry[entries.size()]);
    if (!tmp) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    for (std::size_t i = 0; i < entries.size(); ++i) {
      tmp[i] = orbis::AclEntry{
          .tag = static_cast<orbis::AclTag>(entries[i].tag),
          .type = static_cast<orbis::AclType>(entries[i].type),
          .flags = entries[i].flags,
          .perms = static_cast<orbis::AclPerm>(entries[i].perms),
          .principal_id = entries[i].principal_id,
          .reserved = entries[i].reserved,
      };
    }

    converted = std::span<const orbis::AclEntry>{tmp.get(), entries.size()};
  }

  auto r = m_vol.set_acl(to_ino(node_id), converted);
  return r ? sys::Result<void>{} : std::unexpected(to_sys_error(r.error()));
}

sys::Result<std::size_t> Backend::get_acl(std::uint64_t node_id,
                                          std::span<rt::vfs::AclEntry> out) noexcept {
  std::unique_ptr<orbis::AclEntry[]> tmp{};
  std::span<orbis::AclEntry> dst{};
  if (!out.empty()) {
    tmp.reset(new (std::nothrow) orbis::AclEntry[out.size()]);
    if (!tmp) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    dst = std::span<orbis::AclEntry>{tmp.get(), out.size()};
  }

  auto n = m_vol.get_acl(to_ino(node_id), dst);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  std::size_t copied = std::min<std::size_t>(*n, out.size());
  for (std::size_t i = 0; i < copied; ++i) {
    out[i] = rt::vfs::AclEntry{
        .tag = std::to_underlying(tmp[i].tag),
        .type = std::to_underlying(tmp[i].type),
        .flags = tmp[i].flags,
        .perms = std::to_underlying(tmp[i].perms),
        .principal_id = tmp[i].principal_id,
        .reserved = tmp[i].reserved,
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
        .name_len = static_cast<std::uint32_t>(
            std::min<std::size_t>(sv.name.size(), rt::vfs::MAX_SNAPSHOT_NAME)),
    };
    if (dst.name_len > 0) {
      std::memcpy(dst.name.data(), sv.name.data(), dst.name_len);
    }

    batch.next_snap_id = sv.snap_id + 1;
    return true;
  });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<rt::vfs::Stat> Backend::stat_in_snapshot(std::uint32_t snap_id,
                                                     std::string_view rel_path) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t cur = orbis::ROOT_INODE_ID;
  if (rel_path != "/") {
    std::size_t pos = 1;
    while (pos < rel_path.size()) {
      std::size_t slash = rel_path.find('/', pos);
      std::string_view comp = (slash == std::string_view::npos) ? rel_path.substr(pos)
                                                                : rel_path.substr(pos, slash - pos);
      auto next = m_vol.lookup_in_snapshot(snap_id, cur, comp);
      if (!next) {
        return std::unexpected(to_sys_error(next.error()));
      }

      cur = *next;
      if (slash == std::string_view::npos) {
        break;
      }

      pos = slash + 1;
    }
  }

  auto st = m_vol.stat_in_snapshot(snap_id, cur);
  return st ? sys::Result<rt::vfs::Stat>{make_stat(*st)}
            : std::unexpected(to_sys_error(st.error()));
}

sys::Result<std::size_t> Backend::read_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id,
                                                   std::uint64_t offset,
                                                   std::span<std::byte> out) noexcept {
  auto n = m_vol.read_in_snapshot(snap_id, to_ino(node_id), offset, out);
  return n ? sys::Result<std::size_t>{*n} : std::unexpected(to_sys_error(n.error()));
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
}  // namespace user::orbis_srv

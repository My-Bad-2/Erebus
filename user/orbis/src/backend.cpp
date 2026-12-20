#include "orbis_srv/backend.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include "rt/log.hpp"
#include "rt/vfs/path.hpp"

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

sys::Result<std::uint64_t> Backend::resolve_path(std::uint64_t dir_node_id,
                                                 std::string_view rel_path) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t cur = to_ino(dir_node_id);
  if (rel_path == "/") {
    const auto st = m_vol.stat(cur);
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
    const std::size_t slash = rel_path.find('/', pos);
    const std::string_view comp = (slash == std::string_view::npos)
                                      ? rel_path.substr(pos)
                                      : rel_path.substr(pos, slash - pos);

    auto next = m_vol.lookup(cur, comp);
    if (!next) {
      return std::unexpected(to_sys_error(next.error()));
    }

    cur = *next;
    if (slash == std::string_view::npos) {
      break;
    }

    pos = slash + 1;
  }

  return cur;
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
  FsCaps caps = FsCaps::Sync | FsCaps::Rename;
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

    const std::uint64_t ino = to_ino(dir_node_id);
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
  const std::uint64_t ino = to_ino(node_id);
  if (const auto res = m_vol.close_inode(ino); !res) [[unlikely]] {
    rt::log::warn("close_inode({}) failed (fs_err={})", ino, static_cast<unsigned>(res.error()));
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

  const std::uint64_t ino = to_ino(node_id);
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

  if (rt::vfs::has_flag(flags, IoFlags::Sync)) {
    if (auto synced = m_vol.fsync(); !synced) {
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

  return {};
}

sys::Result<vfs_server::ReadDirBatch> Backend::readdir(std::uint64_t dir_node_id,
                                                       std::uint64_t cursor,
                                                       std::span<DirEntry> out) noexcept {
  const std::uint64_t ino = to_ino(dir_node_id);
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

    const std::size_t n = std::min(ent.name.size(), rt::vfs::MAX_NAME);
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

  auto res = (node_id == 0) ? m_vol.sync() : m_vol.fsync();
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}
}  // namespace user::orbis_srv

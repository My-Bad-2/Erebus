module erebus.vfs_server;

import std;
import erebus.base;
import erebus.rt;
import erebus.sys;
import erebus.libc;

namespace user::vfs_server {
using rt::rpc::Reply;
using rt::vfs::MountFlags;
using rt::vfs::NodeKind;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Rights;

Reply FsServer::handle_open(const rt::rpc::Request& req, std::uint64_t owner,
                            MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::OpenReq>();
  auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!rt::vfs::is_valid_disposition(body->disposition) ||
      !rt::vfs::is_valid_share_mode(body->share)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (body->rights == Rights::None) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  // Strict monotonic rights attenuation: child rights must be a subset of parent dir rights.
  if (!rt::vfs::is_subset(body->rights, dir->rights)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (*path != "/" && !rt::vfs::has_right(dir->rights, Rights::Traverse)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  // Snapshot directory capabilities only permit read-only OpenExisting within that snapshot.
  if (dir->snap_id != 0) {
    constexpr Rights SNAP_ALLOWED =
        Rights::Read | Rights::Execute | Rights::Stat | Rights::Traverse;
    if (body->disposition != OpenDisposition::OpenExisting ||
        !rt::vfs::is_subset(body->rights, SNAP_ALLOWED)) [[unlikely]] {
      return Reply::error(sys::Error::AccessDenied);
    }

    auto* slot = new HandleSlot{};
    if (slot == nullptr) [[unlikely]] {
      return Reply::error(sys::Error::OutOfMemory);
    }

    auto opened = m_backend.open_in_snapshot(dir->snap_id, dir->node_id, *path);
    if (!opened) [[unlikely]] {
      delete slot;
      return Reply::error(opened.error());
    }

    std::uint32_t handle_id = alloc_handle_id(owner);
    slot->owner_badge = owner;
    slot->handle_id = handle_id;
    slot->snap_id = dir->snap_id;
    slot->node_id = opened->node_id;
    slot->rights = body->rights;
    slot->share = body->share;
    slot->kind = opened->stat.kind;
    m_handles.insert(*slot);

    return Reply::ok(rt::vfs::OpenReply{
        .status = OpenStatus::Opened,
        .handle_id = handle_id,
        .stat = opened->stat,
    });
  }

  bool may_create = body->disposition == OpenDisposition::CreateNew ||
                    body->disposition == OpenDisposition::OpenOrCreate;
  if (may_create && !rt::vfs::has_right(dir->rights, Rights::ModifyDir)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (body->disposition == OpenDisposition::TruncateExisting &&
      !rt::vfs::has_right(body->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  // Pre-check share mode on existing nodes before mutating backend state (e.g. Truncate).
  bool need_spare_node = true;
  if (auto existing = m_backend.lookup_node(dir->node_id, *path)) {
    if (!check_share_compat(*existing, body->rights, body->share)) [[unlikely]] {
      return Reply::error(sys::Error::WouldBlock);
    }
    need_spare_node = (find_node(*existing) == nullptr);
  }

  // Pre-allocate HandleSlot and spare NodeState before backend.open() so post-open tracking
  // cannot fail with OOM and leave orphaned newly-created files.
  auto* slot = new HandleSlot{};
  if (slot == nullptr) [[unlikely]] {
    return Reply::error(sys::Error::OutOfMemory);
  }

  NodeState* spare_node = need_spare_node ? new NodeState{} : nullptr;
  if (need_spare_node && spare_node == nullptr) [[unlikely]] {
    delete slot;
    return Reply::error(sys::Error::OutOfMemory);
  }

  auto opened = m_backend.open(dir->node_id, *path, body->rights, body->disposition, body->mode);
  if (!opened) [[unlikely]] {
    delete slot;
    delete spare_node;
    return Reply::error(opened.error());
  }

  if (opened->status == OpenStatus::Reparse || opened->status == OpenStatus::Service) {
    delete slot;
    delete spare_node;

    if (opened->cap.is_null() ||
        (opened->status == OpenStatus::Reparse &&
         (opened->reparse_len == 0 || opened->reparse_len > rt::vfs::MAX_PATH))) [[unlikely]] {
      if (!opened->cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, opened->cap);
      }

      return Reply::error(sys::Error::InvalidState);
    }

    rt::vfs::OpenReply reply{
        .status = opened->status,
        .reparse_flags = opened->reparse_flags | m_mount_flags | badge_flags,
        .reparse_len = opened->reparse_len,
        .stat = opened->stat,
        .reparse_path = opened->reparse_path,
    };

    std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{.src_cap = opened->cap, .rights_mask = sys::CapRights::All, .move = 1},
    };

    return Reply::ok(reply, caps);
  }

  if (!check_share_compat(opened->node_id, body->rights, body->share)) [[unlikely]] {
    m_backend.close(opened->node_id);
    delete slot;
    delete spare_node;
    return Reply::error(sys::Error::WouldBlock);
  }

  if (find_node(opened->node_id) == nullptr && spare_node == nullptr) [[unlikely]] {
    spare_node = new NodeState{};
    if (spare_node == nullptr) [[unlikely]] {
      m_backend.close(opened->node_id);
      delete slot;
      return Reply::error(sys::Error::OutOfMemory);
    }
  }

  track_node_open(opened->node_id, body->rights, body->share, spare_node);
  delete spare_node;

  std::uint32_t handle_id = alloc_handle_id(owner);
  slot->owner_badge = owner;
  slot->handle_id = handle_id;
  slot->node_id = opened->node_id;
  slot->rights = body->rights;
  slot->share = body->share;
  slot->kind = opened->stat.kind;

  m_handles.insert(*slot);

  return Reply::ok(rt::vfs::OpenReply{
      .status = OpenStatus::Opened,
      .handle_id = handle_id,
      .stat = opened->stat,
  });
}

Reply FsServer::handle_close(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::HandleReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  release_handle(slot);
  return Reply::ok();
}

Reply FsServer::handle_stat_handle(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::HandleReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Stat)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto st = (slot->snap_id != 0) ? m_backend.stat_node_in_snapshot(slot->snap_id, slot->node_id)
                                 : m_backend.stat_node(slot->node_id);
  return st ? Reply::ok(*st) : Reply::error(st.error());
}

Reply FsServer::handle_stat_path(const rt::rpc::Request& req, std::uint64_t owner,
                                 MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::PathAtReq>();
  auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (!rt::vfs::has_right(dir->rights, Rights::Stat) ||
      (*path != "/" && !rt::vfs::has_right(dir->rights, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto st = (dir->snap_id != 0) ? m_backend.stat_path_in_snapshot(dir->snap_id, dir->node_id, *path)
                                : m_backend.stat_path(dir->node_id, *path);
  return st ? Reply::ok(*st) : Reply::error(st.error());
}

Reply FsServer::handle_read_inline(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::ReadInlineReq>();
  if (!body || body->len > rt::vfs::MAX_INLINE_IO) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!ulib::maths::checked_add<std::uint64_t>(body->offset, body->len)) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Read)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  rt::vfs::ReadInlineReply reply{};
  std::span<std::byte> dst{reply.data.data(), body->len};
  auto n = (slot->snap_id != 0)
               ? m_backend.read_in_snapshot(slot->snap_id, slot->node_id, body->offset, dst)
               : m_backend.read(slot->node_id, body->offset, dst);
  if (!n) [[unlikely]] {
    return Reply::error(n.error());
  }

  reply.bytes_read = static_cast<std::uint32_t>(*n);
  return Reply::ok(reply);
}

Reply FsServer::handle_write_inline(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::WriteInlineReq>();
  if (!body || body->len > rt::vfs::MAX_INLINE_IO || !rt::vfs::is_valid_io_flags(body->flags))
      [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!ulib::maths::checked_add<std::uint64_t>(body->offset, body->len)) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (slot->snap_id != 0 || !rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto n = m_backend.write(slot->node_id, body->offset,
                           std::span<const std::byte>{body->data.data(), body->len}, body->flags);
  if (!n) [[unlikely]] {
    return Reply::error(n.error());
  }

  return Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n});
}

Reply FsServer::handle_register_buffer(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  auto body = req.read<rt::RegisterBufferReq>();
  sys::CapId vmo = req.cap(0);
  if (!body || vmo.is_null() || body->size_bytes == 0 ||
      body->size_bytes > std::numeric_limits<std::size_t>::max() ||
      (body->size_bytes % sys::PAGE_SIZE) != 0) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  req.release_caps(1);

  auto inserted = m_buffers.insert(owner, vmo, body->size_bytes, body->writable != 0);
  if (!inserted) [[unlikely]] {
    return Reply::error(inserted.error());
  }

  return Reply::ok(rt::BufferReply{.buf_id = (*inserted)->id});
}

Reply FsServer::handle_unregister_buffer(const rt::rpc::Request& req,
                                         std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::BufferIdReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  rt::SharedBufferSlot* buf = m_buffers.find(owner, body->buf_id);
  if (buf == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  release_buffer(buf);
  return Reply::ok();
}

Reply FsServer::handle_vmo_io(const rt::rpc::Request& req, std::uint64_t owner,
                              bool is_write) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::VmoIoReq>();
  if (!body || (is_write && !rt::vfs::is_valid_io_flags(body->flags))) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  const rt::SharedBufferSlot* buf = m_buffers.find(owner, body->buf_id);
  if (slot == nullptr || buf == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  auto buf_end = ulib::maths::checked_add(body->buf_offset, body->len);
  auto file_end = ulib::maths::checked_add(body->file_offset, body->len);
  if (!buf_end || *buf_end > buf->size || !file_end) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!is_write) {
    if (!rt::vfs::has_right(slot->rights, Rights::Read) || !buf->writable) [[unlikely]] {
      return Reply::error(sys::Error::AccessDenied);
    }

    std::span<std::byte> dst{buf->ptr + body->buf_offset, static_cast<std::size_t>(body->len)};
    auto n = (slot->snap_id != 0)
                 ? m_backend.read_in_snapshot(slot->snap_id, slot->node_id, body->file_offset, dst)
                 : m_backend.read(slot->node_id, body->file_offset, dst);
    return n ? Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n}) : Reply::error(n.error());
  }

  if (slot->snap_id != 0 || !rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  std::span<const std::byte> src{buf->ptr + body->buf_offset, static_cast<std::size_t>(body->len)};
  auto n = m_backend.write(slot->node_id, body->file_offset, src, body->flags);
  return n ? Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n}) : Reply::error(n.error());
}

Reply FsServer::handle_truncate(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TruncateReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (slot->snap_id != 0 || !rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.truncate(slot->node_id, body->new_size);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_readdir(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::ReadDirReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (slot->kind != NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Read)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  rt::vfs::ReadDirReply reply{};
  auto limit = std::min<std::size_t>(body->max_entries, rt::vfs::MAX_READDIR_BATCH);
  std::span<rt::vfs::DirEntry> entries_span{reply.entries.data(), limit};
  auto batch = (slot->snap_id != 0) ? m_backend.readdir_in_snapshot(slot->snap_id, slot->node_id,
                                                                    body->cursor, entries_span)
                                    : m_backend.readdir(slot->node_id, body->cursor, entries_span);
  if (!batch) [[unlikely]] {
    return Reply::error(batch.error());
  }

  reply.next_cursor = batch->next_cursor;
  reply.count = batch->count;
  reply.eof = batch->eof ? 1u : 0u;
  return Reply::ok(reply);
}

Reply FsServer::handle_mkdir(const rt::rpc::Request& req, std::uint64_t owner,
                             MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::MkdirReq>();
  auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (dir->snap_id != 0 || !rt::vfs::has_right(dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->rights, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.mkdir(dir->node_id, *path, body->mode);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_unlink(const rt::rpc::Request& req, std::uint64_t owner,
                              MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::PathAtReq>();
  auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (dir->snap_id != 0 || !rt::vfs::has_right(dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->rights, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (auto target = m_backend.lookup_link_node(dir->node_id, *path)) {
    if (!can_delete_node(*target)) [[unlikely]] {
      return Reply::error(sys::Error::WouldBlock);
    }
  }

  auto res = m_backend.unlink(dir->node_id, *path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_rename(const rt::rpc::Request& req, std::uint64_t owner,
                              MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::RenameReq>();
  auto old_path = body ? body->checked_old() : std::nullopt;
  auto new_path = body ? body->checked_new() : std::nullopt;
  if (!body || !old_path || !new_path || !rt::vfs::is_canonical_path(*old_path) ||
      !rt::vfs::is_canonical_path(*new_path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto old_dir = resolve_dir_cap(owner, badge_flags, body->old_dir_handle);
  if (!old_dir) [[unlikely]] {
    return Reply::error(old_dir.error());
  }

  auto new_dir = resolve_dir_cap(owner, badge_flags, body->new_dir_handle);
  if (!new_dir) [[unlikely]] {
    return Reply::error(new_dir.error());
  }

  if (old_dir->snap_id != 0 || new_dir->snap_id != 0 ||
      !rt::vfs::has_right(old_dir->rights, Rights::ModifyDir) ||
      !rt::vfs::has_right(new_dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*old_path) &&
       !rt::vfs::has_right(old_dir->rights, Rights::Traverse)) ||
      (rt::vfs::has_nested_components(*new_path) &&
       !rt::vfs::has_right(new_dir->rights, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto src = m_backend.lookup_link_node(old_dir->node_id, *old_path);
  if (src && !can_delete_node(*src)) [[unlikely]] {
    return Reply::error(sys::Error::WouldBlock);
  }

  if (auto dst = m_backend.lookup_link_node(new_dir->node_id, *new_path)) {
    if ((!src || *dst != *src) && !can_delete_node(*dst)) [[unlikely]] {
      return Reply::error(sys::Error::WouldBlock);
    }
  }

  auto res = m_backend.rename(old_dir->node_id, *old_path, new_dir->node_id, *new_path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_sync(const rt::rpc::Request& req, std::uint64_t owner,
                            MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::HandleReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  std::uint64_t node_id = 0;
  if (body->handle_id != 0) {
    const HandleSlot* slot = find_handle(owner, body->handle_id);
    if (slot == nullptr) {
      return Reply::error(sys::Error::NotFound);
    }

    if (slot->snap_id != 0) [[unlikely]] {
      return Reply::error(sys::Error::AccessDenied);
    }

    node_id = slot->node_id;
  } else if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Admin)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.sync(node_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_get_backing_vmo(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::GetBackingVmoReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  constexpr Rights ALLOWED_MASK = Rights::Read | Rights::Write | Rights::Execute;
  Rights req_r = body->requested_rights;
  if (req_r == Rights::None || !rt::vfs::is_subset(req_r, ALLOWED_MASK)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  if (!rt::vfs::is_subset(req_r, slot->rights) ||
      (slot->snap_id != 0 && rt::vfs::has_right(req_r, Rights::Write))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto backing = (slot->snap_id != 0)
                     ? m_backend.get_backing_vmo_in_snapshot(slot->snap_id, slot->node_id, req_r)
                     : m_backend.get_backing_vmo(slot->node_id, req_r);
  if (!backing) [[unlikely]] {
    return Reply::error(backing.error());
  }

  sys::CapRights cap_rights = sys::CapRights::None;
  if (rt::vfs::has_right(req_r, Rights::Read)) {
    cap_rights = cap_rights | sys::CapRights::Read;
  }

  if (rt::vfs::has_right(req_r, Rights::Write)) {
    cap_rights = cap_rights | sys::CapRights::Write;
  }

  if (rt::vfs::has_right(req_r, Rights::Execute)) {
    cap_rights = cap_rights | sys::CapRights::Execute;
  }

  std::array<sys::CapTransfer, 1> caps{
      sys::CapTransfer{.src_cap = backing->vmo, .rights_mask = cap_rights, .move = 1},
  };
  return Reply::ok(
      rt::vfs::GetBackingVmoReply{
          .file_size = backing->file_size,
          .vmo_pages = backing->vmo_pages,
      },
      caps);
}

Reply FsServer::handle_fs_info(const rt::rpc::Request& req, MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto info = m_backend.info();
  if (rt::vfs::has_flag(m_mount_flags | badge_flags, MountFlags::ReadOnly)) {
    info.caps = info.caps | rt::vfs::FsCaps::ReadOnly;
  }

  if (!m_doorbell_notif.is_null()) {
    info.caps = info.caps | rt::vfs::FsCaps::IoRing;
  }

  return Reply::ok(info);
}

Reply FsServer::handle_release_owner(const rt::rpc::Request& req) noexcept {
  req.release_caps(0);
  if (req.badge() != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::rpc::OwnerReq>();
  if (!body || body->owner_badge == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  release_owner(rt::vfs::unpack_badge_owner(body->owner_badge));
  return Reply::ok();
}

sys::Result<const FsServer::HandleSlot*> FsServer::require_handle(std::uint64_t owner,
                                                                  std::uint32_t handle_id,
                                                                  Rights required) noexcept {
  const HandleSlot* slot = find_handle(owner, handle_id);
  if (slot == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (!rt::vfs::has_right(slot->rights, required)) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  return slot;
}

sys::Result<std::span<std::byte>> FsServer::resolve_vmo_slice(std::uint64_t owner,
                                                              std::uint32_t buf_id,
                                                              std::uint64_t offset,
                                                              std::uint64_t len,
                                                              bool require_writable) noexcept {
  const rt::SharedBufferSlot* buf = m_buffers.find(owner, buf_id);
  if (buf == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (require_writable && !buf->writable) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  auto end = ulib::maths::checked_add(offset, len);
  if (!end || *end > buf->size) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  return std::span{buf->ptr + offset, len};
}

Reply FsServer::handle_set_attr(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::SetAttrReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  constexpr auto ALLOWED = std::to_underlying(rt::vfs::SetAttrMask::All);
  if ((std::to_underlying(body->mask) & ~ALLOWED) != 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.set_attr((*slot)->node_id, *body);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_link(const rt::rpc::Request& req, std::uint64_t owner,
                            MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::RenameReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto old_path = body->checked_old();
  auto new_path = body->checked_new();
  if (!old_path || !new_path || !rt::vfs::is_canonical_path(*old_path) ||
      !rt::vfs::is_canonical_path(*new_path) || *old_path == "/" || *new_path == "/") [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto old_dir = resolve_dir_cap(owner, badge_flags, body->old_dir_handle);
  auto new_dir = resolve_dir_cap(owner, badge_flags, body->new_dir_handle);
  if (!old_dir) {
    return Reply::error(old_dir.error());
  }

  if (!new_dir) {
    return Reply::error(new_dir.error());
  }

  if (old_dir->snap_id != 0 || new_dir->snap_id != 0 ||
      !rt::vfs::has_right(old_dir->rights, Rights::Traverse) ||
      !rt::vfs::has_right(new_dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*new_path) &&
       !rt::vfs::has_right(new_dir->rights, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.link(old_dir->node_id, *old_path, new_dir->node_id, *new_path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_symlink(const rt::rpc::Request& req, std::uint64_t owner,
                               MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::SymlinkReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto path = body->checked_path();
  auto target = body->checked_target();
  if (!path || !target || !rt::vfs::is_canonical_path(*path) || *path == "/" ||
      target->find('\0') != std::string_view::npos) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) {
    return Reply::error(dir.error());
  }

  if (dir->snap_id != 0 || !rt::vfs::has_right(dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->rights, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.symlink(dir->node_id, *path, *target);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_readlink(const rt::rpc::Request& req, std::uint64_t owner,
                                MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::PathAtReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto path = body->checked_path();
  if (!path || !rt::vfs::is_canonical_path(*path) || *path == "/") [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) {
    return Reply::error(dir.error());
  }

  if (!rt::vfs::has_right(dir->rights, Rights::Stat) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->rights, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  rt::vfs::ReadlinkReply reply{};
  auto n = (dir->snap_id != 0)
               ? m_backend.readlink_in_snapshot(dir->snap_id, dir->node_id, *path, reply.target)
               : m_backend.readlink(dir->node_id, *path, reply.target);
  if (!n) {
    return Reply::error(n.error());
  }

  reply.target_len = static_cast<std::uint16_t>(*n);
  return Reply::ok(reply);
}

Reply FsServer::handle_fallocate(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::FallocateReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  if (!ulib::maths::checked_add<std::uint64_t>(body->offset, body->len)) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if ((*slot)->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.fallocate((*slot)->node_id, body->offset, body->len, body->mode);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_reflink(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::ReflinkReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto src = require_handle(owner, body->src_handle, Rights::Read);
  if (!src) {
    return Reply::error(src.error());
  }

  auto dst = require_handle(owner, body->dst_handle, Rights::Write);
  if (!dst) {
    return Reply::error(dst.error());
  }

  if ((*src)->snap_id != 0 || (*dst)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if ((*src)->kind != NodeKind::Regular || (*dst)->kind != NodeKind::Regular) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.reflink((*src)->node_id, (*dst)->node_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_set_xattr(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::SetXattrReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto name = body->checked_name();
  if (!name || name->find('\0') != std::string_view::npos) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!rt::vfs::is_valid_xattr_flags(body->flags)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  std::span<const std::byte> val{};
  if (body->buf_id == 0) {
    auto inl = body->checked_inline_val();
    if (!inl) [[unlikely]] {
      return Reply::error(sys::Error::InvalidArgument);
    }

    val = *inl;
  } else {
    auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, body->val_len, false);
    if (!slice) {
      return Reply::error(slice.error());
    }

    val = *slice;
  }

  auto res = m_backend.set_xattr((*slot)->node_id, *name, val, body->flags);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_get_xattr(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::GetXattrReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto name = body->checked_name();
  if (!name || name->find('\0') != std::string_view::npos) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Stat);
  if (!slot) {
    return Reply::error(slot.error());
  }

  rt::vfs::GetXattrReply reply{};
  if (body->buf_id == 0) {
    std::size_t cap =
        static_cast<std::size_t>(std::min<std::uint64_t>(body->max_len, rt::vfs::MAX_INLINE_IO));
    std::span<std::byte> dst{reply.inline_val.data(), cap};
    auto n = ((*slot)->snap_id != 0)
                 ? m_backend.get_xattr_in_snapshot((*slot)->snap_id, (*slot)->node_id, *name, dst)
                 : m_backend.get_xattr((*slot)->node_id, *name, dst);
    if (!n) {
      return Reply::error(n.error());
    }

    reply.val_len = *n;
    reply.inline_len = static_cast<std::uint32_t>(std::min<std::size_t>(*n, cap));
    return Reply::ok(reply);
  }

  auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, body->max_len, true);
  if (!slice) {
    return Reply::error(slice.error());
  }

  auto n = ((*slot)->snap_id != 0)
               ? m_backend.get_xattr_in_snapshot((*slot)->snap_id, (*slot)->node_id, *name, *slice)
               : m_backend.get_xattr((*slot)->node_id, *name, *slice);
  if (!n) {
    return Reply::error(n.error());
  }

  reply.val_len = *n;
  reply.inline_len = 0;
  return Reply::ok(reply);
}

Reply FsServer::handle_remove_xattr(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::RemoveXattrReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto name = body->checked_name();
  if (!name || name->find('\0') != std::string_view::npos) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.remove_xattr((*slot)->node_id, *name);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_list_xattr(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::ListXattrReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Stat);
  if (!slot) {
    return Reply::error(slot.error());
  }

  rt::vfs::ListXattrReply reply{};
  auto batch = ((*slot)->snap_id != 0)
                   ? m_backend.list_xattr_in_snapshot((*slot)->snap_id, (*slot)->node_id,
                                                      body->cursor, reply.names)
                   : m_backend.list_xattr((*slot)->node_id, body->cursor, reply.names);
  if (!batch) {
    return Reply::error(batch.error());
  }

  reply.next_cursor = batch->next_cursor;
  reply.bytes_len = batch->bytes_len;
  reply.count = batch->count;
  reply.eof = batch->eof ? 1u : 0u;
  return Reply::ok(reply);
}

Reply FsServer::handle_set_acl(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::SetAclReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (body->buf_id == 0) {
    if (body->entry_count > rt::vfs::MAX_INLINE_ACL_ENTRIES) [[unlikely]] {
      return Reply::error(sys::Error::InvalidArgument);
    }

    auto res = m_backend.set_acl((*slot)->node_id, std::span<const rt::vfs::AclEntry>{
                                                       body->entries.data(), body->entry_count});
    return res ? Reply::ok() : Reply::error(res.error());
  }

  auto bytes =
      ulib::maths::checked_mul<std::uint64_t>(body->entry_count, sizeof(rt::vfs::AclEntry));
  if (!bytes) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, *bytes, false);
  if (!slice) {
    return Reply::error(slice.error());
  }

  // Copy out of client-shared VMO to prevent TOCTOU and alignment UB.
  std::unique_ptr<rt::vfs::AclEntry[]> tmp{};
  std::span<const rt::vfs::AclEntry> entries{};
  if (body->entry_count > 0) {
    tmp.reset(new rt::vfs::AclEntry[body->entry_count]);
    if (!tmp) [[unlikely]] {
      return Reply::error(sys::Error::OutOfMemory);
    }

    std::memcpy(tmp.get(), slice->data(), slice->size());
    entries = std::span<const rt::vfs::AclEntry>{tmp.get(), body->entry_count};
  }

  auto res = m_backend.set_acl((*slot)->node_id, entries);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_get_acl(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::GetAclReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Stat);
  if (!slot) {
    return Reply::error(slot.error());
  }

  rt::vfs::GetAclReply reply{};
  if (body->buf_id == 0) {
    std::size_t cap = std::min<std::size_t>(body->max_entries, rt::vfs::MAX_INLINE_ACL_ENTRIES);
    std::span<rt::vfs::AclEntry> dst{reply.entries.data(), cap};
    auto n = ((*slot)->snap_id != 0)
                 ? m_backend.get_acl_in_snapshot((*slot)->snap_id, (*slot)->node_id, dst)
                 : m_backend.get_acl((*slot)->node_id, dst);
    if (!n) {
      return Reply::error(n.error());
    }

    reply.entry_count = static_cast<std::uint32_t>(*n);
    reply.inline_count = static_cast<std::uint32_t>(std::min<std::size_t>(*n, cap));
    return Reply::ok(reply);
  }

  auto bytes =
      ulib::maths::checked_mul<std::uint64_t>(body->max_entries, sizeof(rt::vfs::AclEntry));
  if (!bytes) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, *bytes, true);
  if (!slice) {
    return Reply::error(slice.error());
  }

  std::unique_ptr<rt::vfs::AclEntry[]> tmp{};
  std::span<rt::vfs::AclEntry> dst{};
  if (body->max_entries > 0) {
    tmp.reset(new rt::vfs::AclEntry[body->max_entries]);
    if (!tmp) [[unlikely]] {
      return Reply::error(sys::Error::OutOfMemory);
    }

    dst = std::span<rt::vfs::AclEntry>{tmp.get(), body->max_entries};
  }

  auto n = ((*slot)->snap_id != 0)
               ? m_backend.get_acl_in_snapshot((*slot)->snap_id, (*slot)->node_id, dst)
               : m_backend.get_acl((*slot)->node_id, dst);
  if (!n) {
    return Reply::error(n.error());
  }

  std::size_t copied = std::min<std::size_t>(*n, body->max_entries);
  if (copied > 0) {
    std::memcpy(slice->data(), tmp.get(), copied * sizeof(rt::vfs::AclEntry));
  }

  reply.entry_count = static_cast<std::uint32_t>(*n);
  reply.inline_count = 0;
  return Reply::ok(reply);
}

Reply FsServer::handle_remove_acl(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::HandleReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.remove_acl((*slot)->node_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_snapshot_create(const rt::rpc::Request& req,
                                       MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Admin)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotCreateReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  auto name = body->checked_name();
  if (!name || name->find('\0') != std::string_view::npos ||
      name->find('/') != std::string_view::npos) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto id = m_backend.create_snapshot(*name, body->parent_snap_id);
  return id ? Reply::ok(rt::vfs::SnapshotIdReply{.snap_id = *id}) : Reply::error(id.error());
}

Reply FsServer::handle_snapshot_delete(const rt::rpc::Request& req,
                                       MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Admin)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotIdReq>();
  if (!body || body->snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.delete_snapshot(body->snap_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_snapshot_stat(const rt::rpc::Request& req, MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Stat)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotIdReq>();
  if (!body || body->snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto info = m_backend.stat_snapshot(body->snap_id);
  return info ? Reply::ok(*info) : Reply::error(info.error());
}

Reply FsServer::handle_snapshot_list(const rt::rpc::Request& req, MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Stat)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotListReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  std::size_t cap = std::min<std::size_t>(body->max_entries, rt::vfs::MAX_SNAPSHOT_LIST_BATCH);
  rt::vfs::SnapshotListReply reply{};
  auto batch = m_backend.list_snapshots(
      body->start_snap_id, std::span<rt::vfs::SnapshotInfo>{reply.entries.data(), cap});
  if (!batch) {
    return Reply::error(batch.error());
  }

  reply.next_snap_id = batch->next_snap_id;
  reply.count = batch->count;
  reply.eof = batch->eof ? 1u : 0u;
  return Reply::ok(reply);
}

Reply FsServer::handle_snapshot_stat_path(const rt::rpc::Request& req,
                                          MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Stat)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotStatPathReq>();
  if (!body || body->snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto path = body->checked_path();
  if (!path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto st = m_backend.stat_in_snapshot(body->snap_id, *path);
  return st ? Reply::ok(*st) : Reply::error(st.error());
}

Reply FsServer::handle_snapshot_read(const rt::rpc::Request& req, std::uint64_t owner,
                                     MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Read)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto body = req.read<rt::vfs::SnapshotReadReq>();
  if (!body || body->snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!ulib::maths::checked_add<std::uint64_t>(body->file_offset, body->len)) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, body->len, true);
  if (!slice) {
    return Reply::error(slice.error());
  }

  auto n = m_backend.read_in_snapshot(body->snap_id, body->node_id, body->file_offset, *slice);
  return n ? Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n}) : Reply::error(n.error());
}

Reply FsServer::handle_snapshot_open(const rt::rpc::Request& req, std::uint64_t owner,
                                     MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::SnapshotOpenReq>();
  auto path = body ? body->checked_path() : std::nullopt;
  if (!body || body->snap_id == 0 || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  constexpr Rights SNAP_ALLOWED = Rights::Read | Rights::Execute | Rights::Stat | Rights::Traverse;
  if (body->rights == Rights::None) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  if (!rt::vfs::is_subset(body->rights, SNAP_ALLOWED)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (dir->snap_id != 0 && dir->snap_id != body->snap_id) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!rt::vfs::is_subset(body->rights, dir->rights) ||
      (*path != "/" && !rt::vfs::has_right(dir->rights, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto* slot = new HandleSlot{};
  if (slot == nullptr) [[unlikely]] {
    return Reply::error(sys::Error::OutOfMemory);
  }

  auto opened = m_backend.open_in_snapshot(body->snap_id, dir->node_id, *path);
  if (!opened) [[unlikely]] {
    delete slot;
    return Reply::error(opened.error());
  }

  std::uint32_t handle_id = alloc_handle_id(owner);
  slot->owner_badge = owner;
  slot->handle_id = handle_id;
  slot->snap_id = body->snap_id;
  slot->node_id = opened->node_id;
  slot->rights = body->rights;
  slot->share = rt::vfs::ShareMode::All;
  slot->kind = opened->stat.kind;
  m_handles.insert(*slot);

  return Reply::ok(rt::vfs::OpenReply{
      .status = OpenStatus::Opened,
      .handle_id = handle_id,
      .stat = opened->stat,
  });
}

Reply FsServer::handle_tx_begin(const rt::rpc::Request& req, std::uint64_t owner,
                                MountFlags badge_flags) noexcept {
  req.release_caps(0);
  if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto tx = m_backend.tx_begin(owner);
  return tx ? Reply::ok(rt::vfs::TxIdReply{.tx_id = *tx}) : Reply::error(tx.error());
}

Reply FsServer::handle_tx_stage_write(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TxStageWriteReq>();
  if (!body || body->tx_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto slot = require_handle(owner, body->handle_id, Rights::Write);
  if (!slot) {
    return Reply::error(slot.error());
  }

  if ((*slot)->snap_id != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if ((*slot)->kind != NodeKind::Regular) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  std::span<const std::byte> data{};
  if (body->buf_id == 0) {
    if (body->inline_len > rt::vfs::MAX_INLINE_IO) [[unlikely]] {
      return Reply::error(sys::Error::InvalidArgument);
    }

    if (!ulib::maths::checked_add<std::uint64_t>(body->file_offset, body->inline_len))
        [[unlikely]] {
      return Reply::error(sys::Error::OutOfBounds);
    }

    data = std::span<const std::byte>{body->inline_data.data(), body->inline_len};
  } else {
    if (!ulib::maths::checked_add<std::uint64_t>(body->file_offset, body->len)) [[unlikely]] {
      return Reply::error(sys::Error::OutOfBounds);
    }

    auto slice = resolve_vmo_slice(owner, body->buf_id, body->buf_offset, body->len, false);
    if (!slice) {
      return Reply::error(slice.error());
    }

    data = *slice;
  }

  auto res =
      m_backend.tx_stage_write(owner, body->tx_id, (*slot)->node_id, body->file_offset, data);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_tx_stage_rename(const rt::rpc::Request& req, std::uint64_t owner,
                                       MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TxStageRenameReq>();
  if (!body || body->tx_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto old_path = body->checked_old();
  auto new_path = body->checked_new();
  if (!old_path || !new_path || !rt::vfs::is_canonical_path(*old_path) ||
      !rt::vfs::is_canonical_path(*new_path) || *old_path == "/" || *new_path == "/") [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto old_dir = resolve_dir_cap(owner, badge_flags, body->old_dir_handle);
  auto new_dir = resolve_dir_cap(owner, badge_flags, body->new_dir_handle);
  if (!old_dir) {
    return Reply::error(old_dir.error());
  }

  if (!new_dir) {
    return Reply::error(new_dir.error());
  }

  if (old_dir->snap_id != 0 || new_dir->snap_id != 0 ||
      !rt::vfs::has_right(old_dir->rights, Rights::ModifyDir) ||
      !rt::vfs::has_right(new_dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*old_path) &&
       !rt::vfs::has_right(old_dir->rights, Rights::Traverse)) ||
      (rt::vfs::has_nested_components(*new_path) &&
       !rt::vfs::has_right(new_dir->rights, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.tx_stage_rename(owner, body->tx_id, old_dir->node_id, *old_path,
                                       new_dir->node_id, *new_path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_tx_stage_unlink(const rt::rpc::Request& req, std::uint64_t owner,
                                       MountFlags badge_flags) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TxStageUnlinkReq>();
  if (!body || body->tx_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto path = body->checked_path();
  if (!path || !rt::vfs::is_canonical_path(*path) || *path == "/") [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) {
    return Reply::error(dir.error());
  }

  if (dir->snap_id != 0 || !rt::vfs::has_right(dir->rights, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->rights, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  auto res = m_backend.tx_stage_unlink(owner, body->tx_id, dir->node_id, *path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_tx_commit(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TxIdReq>();
  if (!body || body->tx_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.tx_commit(owner, body->tx_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_tx_abort(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  auto body = req.read<rt::vfs::TxIdReq>();
  if (!body || body->tx_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  auto res = m_backend.tx_abort(owner, body->tx_id);
  return res ? Reply::ok() : Reply::error(res.error());
}
}  // namespace user::vfs_server

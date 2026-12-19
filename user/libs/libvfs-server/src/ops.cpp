#include <algorithm>
#include <array>
#include <math/maths.hpp>
#include <new>
#include <span>

#include "rt/registry.hpp"
#include "sys/syscalls.hpp"
#include "vfs_server/server.hpp"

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
  const auto body = req.read<rt::vfs::OpenReq>();
  const auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!rt::vfs::is_valid_disposition(body->disposition) ||
      !rt::vfs::is_valid_share_mode(body->share)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  const auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  const auto [dir_node_id, dir_rights] = *dir;

  if (body->rights == Rights::None) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  // Strict monotonic rights attenuation: child rights must be a subset of parent dir rights.
  if (!rt::vfs::is_subset(body->rights, dir_rights)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (*path != "/" && !rt::vfs::has_right(dir_rights, Rights::Traverse)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const bool may_create = body->disposition == OpenDisposition::CreateNew ||
                          body->disposition == OpenDisposition::OpenOrCreate;
  if (may_create && !rt::vfs::has_right(dir_rights, Rights::ModifyDir)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (body->disposition == OpenDisposition::TruncateExisting &&
      !rt::vfs::has_right(body->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (m_handle_count >= MAX_HANDLES_TOTAL) [[unlikely]] {
    return Reply::error(sys::Error::QuotaExceeded);
  }

  OwnerQuota* quota = find_or_create_quota(owner);
  if (quota == nullptr) [[unlikely]] {
    return Reply::error(sys::Error::OutOfMemory);
  }

  if (quota->handle_count >= MAX_HANDLES_PER_OWNER) [[unlikely]] {
    maybe_prune_quota(quota);
    return Reply::error(sys::Error::QuotaExceeded);
  }

  // Pre-check share mode on existing nodes before mutating backend state (e.g. Truncate).
  bool need_spare_node = true;
  if (const auto existing = m_backend.lookup_node(dir_node_id, *path)) {
    if (!check_share_compat(*existing, body->rights, body->share)) [[unlikely]] {
      maybe_prune_quota(quota);
      return Reply::error(sys::Error::WouldBlock);
    }
    need_spare_node = (find_node(*existing) == nullptr);
  }

  // Pre-allocate HandleSlot and spare NodeState before backend.open() so post-open tracking
  // cannot fail with OOM and leave orphaned newly-created files.
  auto* slot = new (std::nothrow_t{}) HandleSlot{};
  NodeState* spare_node = need_spare_node ? new (std::nothrow_t{}) NodeState{} : nullptr;
  if (slot == nullptr || (need_spare_node && spare_node == nullptr)) [[unlikely]] {
    delete slot;
    delete spare_node;
    maybe_prune_quota(quota);
    return Reply::error(sys::Error::OutOfMemory);
  }

  auto opened = m_backend.open(dir_node_id, *path, body->rights, body->disposition, body->mode);
  if (!opened) [[unlikely]] {
    delete slot;
    delete spare_node;
    maybe_prune_quota(quota);
    return Reply::error(opened.error());
  }

  if (opened->status == OpenStatus::Reparse || opened->status == OpenStatus::Service) {
    delete slot;
    delete spare_node;
    maybe_prune_quota(quota);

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

    const std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{.src_cap = opened->cap, .rights_mask = sys::CapRights::All, .move = 1},
    };

    return Reply::ok(reply, caps);
  }

  if (!check_share_compat(opened->node_id, body->rights, body->share)) [[unlikely]] {
    m_backend.close(opened->node_id);
    delete slot;
    delete spare_node;
    maybe_prune_quota(quota);
    return Reply::error(sys::Error::WouldBlock);
  }

  if (find_node(opened->node_id) == nullptr && spare_node == nullptr) [[unlikely]] {
    spare_node = new (std::nothrow_t{}) NodeState{};
    if (spare_node == nullptr) {
      m_backend.close(opened->node_id);
      delete slot;
      maybe_prune_quota(quota);
      return Reply::error(sys::Error::OutOfMemory);
    }
  }

  track_node_open(opened->node_id, body->rights, body->share, spare_node);
  delete spare_node;

  const std::uint32_t handle_id = alloc_handle_id(owner);
  slot->owner_badge = owner;
  slot->handle_id = handle_id;
  slot->node_id = opened->node_id;
  slot->rights = body->rights;
  slot->share = body->share;
  slot->kind = opened->stat.kind;

  m_handles.insert(*slot);
  ++m_handle_count;
  ++quota->handle_count;

  return Reply::ok(rt::vfs::OpenReply{
      .status = OpenStatus::Opened,
      .handle_id = handle_id,
      .stat = opened->stat,
  });
}

Reply FsServer::handle_close(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::HandleReq>();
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
  const auto body = req.read<rt::vfs::HandleReq>();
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

  const auto st = m_backend.stat_node(slot->node_id);
  return st ? Reply::ok(*st) : Reply::error(st.error());
}

Reply FsServer::handle_stat_path(const rt::rpc::Request& req, std::uint64_t owner,
                                 MountFlags badge_flags) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::PathAtReq>();
  const auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (!rt::vfs::has_right(dir->second, Rights::Stat) ||
      (*path != "/" && !rt::vfs::has_right(dir->second, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto st = m_backend.stat_path(dir->first, *path);
  return st ? Reply::ok(*st) : Reply::error(st.error());
}

Reply FsServer::handle_read_inline(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::ReadInlineReq>();
  if (!body || body->len > rt::vfs::MAX_INLINE_IO) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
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
  const auto n = m_backend.read(slot->node_id, body->offset,
                                std::span<std::byte>{reply.data.data(), body->len});
  if (!n) [[unlikely]] {
    return Reply::error(n.error());
  }

  reply.bytes_read = static_cast<std::uint32_t>(*n);
  return Reply::ok(reply);
}

Reply FsServer::handle_write_inline(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::WriteInlineReq>();
  if (!body || body->len > rt::vfs::MAX_INLINE_IO || !rt::vfs::is_valid_io_flags(body->flags))
      [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto n =
      m_backend.write(slot->node_id, body->offset,
                      std::span<const std::byte>{body->data.data(), body->len}, body->flags);
  if (!n) [[unlikely]] {
    return Reply::error(n.error());
  }

  return Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n});
}

Reply FsServer::handle_register_buffer(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  const auto body = req.read<rt::RegisterBufferReq>();
  const sys::CapId vmo = req.cap(0);
  if (!body || vmo.is_null() || body->size_bytes == 0 || body->size_bytes > MAX_BUFFER_BYTES ||
      (body->size_bytes % sys::PAGE_SIZE) != 0) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  req.release_caps(1);

  if (m_buffers.size() >= MAX_BUFFERS_TOTAL) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, vmo);
    return Reply::error(sys::Error::QuotaExceeded);
  }

  OwnerQuota* quota = find_or_create_quota(owner);
  if (quota == nullptr) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, vmo);
    return Reply::error(sys::Error::OutOfMemory);
  }

  if (quota->buffer_count >= MAX_BUFFERS_PER_OWNER) [[unlikely]] {
    maybe_prune_quota(quota);
    (void)sys::cap::remove(sys::NULL_CAP, vmo);
    return Reply::error(sys::Error::QuotaExceeded);
  }

  const auto inserted = m_buffers.insert(owner, vmo, body->size_bytes, body->writable != 0);
  if (!inserted) [[unlikely]] {
    maybe_prune_quota(quota);
    return Reply::error(inserted.error());
  }

  ++quota->buffer_count;
  return Reply::ok(rt::BufferReply{.buf_id = (*inserted)->id});
}

Reply FsServer::handle_unregister_buffer(const rt::rpc::Request& req,
                                         std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::BufferIdReq>();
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
  const auto body = req.read<rt::vfs::VmoIoReq>();
  if (!body || (is_write && !rt::vfs::is_valid_io_flags(body->flags))) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  const rt::SharedBufferSlot* buf = m_buffers.find(owner, body->buf_id);
  if (slot == nullptr || buf == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  const auto buf_end = ulib::maths::checked_add(body->buf_offset, body->len);
  if (!buf_end || *buf_end > buf->size) [[unlikely]] {
    return Reply::error(sys::Error::OutOfBounds);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (!is_write) {
    if (!rt::vfs::has_right(slot->rights, Rights::Read) || !buf->writable) [[unlikely]] {
      return Reply::error(sys::Error::AccessDenied);
    }

    const std::span<std::byte> dst{buf->ptr + body->buf_offset,
                                   static_cast<std::size_t>(body->len)};
    const auto n = m_backend.read(slot->node_id, body->file_offset, dst);
    return n ? Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n}) : Reply::error(n.error());
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const std::span<const std::byte> src{buf->ptr + body->buf_offset,
                                       static_cast<std::size_t>(body->len)};
  const auto n = m_backend.write(slot->node_id, body->file_offset, src, body->flags);
  return n ? Reply::ok(rt::vfs::IoReply{.bytes_transferred = *n}) : Reply::error(n.error());
}

Reply FsServer::handle_truncate(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::TruncateReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  if (!rt::vfs::has_right(slot->rights, Rights::Write)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (slot->kind == NodeKind::Directory) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto res = m_backend.truncate(slot->node_id, body->new_size);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_readdir(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::ReadDirReq>();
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
  const auto limit = std::min<std::size_t>(body->max_entries, rt::vfs::MAX_READDIR_BATCH);
  const auto batch = m_backend.readdir(slot->node_id, body->cursor,
                                       std::span<rt::vfs::DirEntry>{reply.entries.data(), limit});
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
  const auto body = req.read<rt::vfs::MkdirReq>();
  const auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (!rt::vfs::has_right(dir->second, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->second, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto res = m_backend.mkdir(dir->first, *path, body->mode);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_unlink(const rt::rpc::Request& req, std::uint64_t owner,
                              MountFlags badge_flags) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::PathAtReq>();
  const auto path = body ? body->checked_path() : std::nullopt;
  if (!body || !path || !rt::vfs::is_canonical_path(*path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto dir = resolve_dir_cap(owner, badge_flags, body->dir_handle);
  if (!dir) [[unlikely]] {
    return Reply::error(dir.error());
  }

  if (!rt::vfs::has_right(dir->second, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*path) && !rt::vfs::has_right(dir->second, Rights::Traverse)))
      [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  if (const auto target = m_backend.lookup_node(dir->first, *path)) {
    if (!can_delete_node(*target)) [[unlikely]] {
      return Reply::error(sys::Error::WouldBlock);
    }
  }

  const auto res = m_backend.unlink(dir->first, *path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_rename(const rt::rpc::Request& req, std::uint64_t owner,
                              MountFlags badge_flags) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::RenameReq>();
  const auto old_path = body ? body->checked_old() : std::nullopt;
  const auto new_path = body ? body->checked_new() : std::nullopt;
  if (!body || !old_path || !new_path || !rt::vfs::is_canonical_path(*old_path) ||
      !rt::vfs::is_canonical_path(*new_path)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  const auto old_dir = resolve_dir_cap(owner, badge_flags, body->old_dir_handle);
  if (!old_dir) [[unlikely]] {
    return Reply::error(old_dir.error());
  }

  const auto new_dir = resolve_dir_cap(owner, badge_flags, body->new_dir_handle);
  if (!new_dir) [[unlikely]] {
    return Reply::error(new_dir.error());
  }

  if (!rt::vfs::has_right(old_dir->second, Rights::ModifyDir) ||
      !rt::vfs::has_right(new_dir->second, Rights::ModifyDir) ||
      (rt::vfs::has_nested_components(*old_path) &&
       !rt::vfs::has_right(old_dir->second, Rights::Traverse)) ||
      (rt::vfs::has_nested_components(*new_path) &&
       !rt::vfs::has_right(new_dir->second, Rights::Traverse))) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto src = m_backend.lookup_node(old_dir->first, *old_path);
  if (src && !can_delete_node(*src)) [[unlikely]] {
    return Reply::error(sys::Error::WouldBlock);
  }

  if (const auto dst = m_backend.lookup_node(new_dir->first, *new_path)) {
    if ((!src || *dst != *src) && !can_delete_node(*dst)) [[unlikely]] {
      return Reply::error(sys::Error::WouldBlock);
    }
  }

  const auto res = m_backend.rename(old_dir->first, *old_path, new_dir->first, *new_path);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_sync(const rt::rpc::Request& req, std::uint64_t owner,
                            MountFlags badge_flags) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::HandleReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  std::uint64_t node_id = 0;
  if (body->handle_id != 0) {
    const HandleSlot* slot = find_handle(owner, body->handle_id);
    if (slot == nullptr) {
      return Reply::error(sys::Error::NotFound);
    }
    node_id = slot->node_id;
  } else if (!rt::vfs::has_right(root_rights(badge_flags), Rights::Admin)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto res = m_backend.sync(node_id);
  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FsServer::handle_get_backing_vmo(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::GetBackingVmoReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  const HandleSlot* slot = find_handle(owner, body->handle_id);
  if (slot == nullptr) {
    return Reply::error(sys::Error::NotFound);
  }

  constexpr Rights ALLOWED_MASK = Rights::Read | Rights::Write | Rights::Execute;
  const Rights req_r = body->requested_rights;
  if (req_r == Rights::None || !rt::vfs::is_subset(req_r, ALLOWED_MASK)) [[unlikely]] {
    return Reply::error(sys::Error::InvalidFlags);
  }

  if (!rt::vfs::is_subset(req_r, slot->rights)) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto backing = m_backend.get_backing_vmo(slot->node_id, req_r);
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

  const std::array<sys::CapTransfer, 1> caps{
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

  const auto body = req.read<rt::rpc::OwnerReq>();
  if (!body || body->owner_badge == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  release_owner(rt::vfs::unpack_badge_owner(body->owner_badge));
  return Reply::ok();
}
}  // namespace user::vfs_server

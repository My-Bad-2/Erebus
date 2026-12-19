#include "vfs/service.hpp"

#include <array>
#include <containers/vector.hpp>
#include <cstring>
#include <new>
#include <utility>

#include "rt/registry.hpp"
#include "sys/syscalls.hpp"
#include "vfs/devtmpfs.hpp"

namespace user::vfs {
using rt::rpc::Reply;
using rt::vfs::FsOp;
using rt::vfs::MountFlags;
using rt::vfs::VfsOp;

namespace {
constexpr auto CLIENT_FS_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;

// Probing two distinct non-zero badges guarantees `ep` is an unbadged, mintable endpoint.
[[nodiscard]] sys::Result<void> validate_fs_endpoint(sys::CapId ep) noexcept {
  if (ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  for (const std::uint64_t probe_badge : {1, 2}) {
    auto probe = sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP, CLIENT_FS_RIGHTS, probe_badge);
    if (!probe) [[unlikely]] {
      return std::unexpected(probe.error());
    }

    (void)sys::cap::remove(sys::NULL_CAP, *probe);
  }

  return {};
}
}  // namespace

VfsService::~VfsService() noexcept { unmount_all(); }

void VfsService::unmount_all() noexcept {
  rt::LockGuard guard{m_lock};
  while (MountEntry* m = m_mounts.first()) {
    m_mounts.erase(*m);
    if (!m->fs_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m->fs_ep);
    }

    delete m;
  }
  m_mount_count = 0;
}

VfsService::MountEntry* VfsService::find_mount_by_id_locked(std::uint32_t mount_id) noexcept {
  MountEntry* m = m_mounts.lower_bound(
      mount_id,
      [](const MountEntry& item, std::uint32_t id) noexcept { return item.mount_id < id; });
  return (m != nullptr && m->mount_id == mount_id) ? m : nullptr;
}

VfsService::MountEntry* VfsService::find_exact_mount_locked(
    std::string_view canonical_path) noexcept {
  for (auto& m : m_mounts) {
    if (m.path_view() == canonical_path) {
      return &m;
    }
  }

  return nullptr;
}

VfsService::MountEntry* VfsService::match_longest_locked(std::string_view canonical_path) noexcept {
  MountEntry* best = nullptr;
  for (auto& m : m_mounts) {
    const std::string_view p = m.path_view();
    if (rt::vfs::prefix_matches(canonical_path, p) &&
        (best == nullptr || p.size() > best->path_len)) {
      best = &m;
    }
  }

  return best;
}

std::uint32_t VfsService::alloc_mount_id_locked() noexcept {
  while (true) {
    std::uint32_t id = m_next_mount_id++;
    if (id == 0) {
      id = m_next_mount_id++;
    }

    if (find_mount_by_id_locked(id) == nullptr) {
      return id;
    }
  }
}

sys::Result<std::uint32_t> VfsService::mount_locked(std::string_view canonical_path,
                                                    sys::CapId fs_ep, std::uint64_t owner_badge,
                                                    MountFlags flags) noexcept {
  if (m_mount_count >= MAX_MOUNTS) [[unlikely]] {
    return std::unexpected(sys::Error::QuotaExceeded);
  }

  if (find_exact_mount_locked(canonical_path) != nullptr) {
    return std::unexpected(sys::Error::InvalidState);
  }

  auto* entry = new (std::nothrow_t{}) MountEntry{};
  if (entry == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  entry->mount_id = alloc_mount_id_locked();
  entry->owner_badge = owner_badge;
  entry->fs_ep = fs_ep;
  entry->flags = flags;
  entry->path_len = static_cast<std::uint16_t>(canonical_path.size());
  std::memcpy(entry->path.data(), canonical_path.data(), canonical_path.size());

  m_mounts.insert(*entry);
  ++m_mount_count;
  return entry->mount_id;
}

sys::Result<std::uint32_t> VfsService::mount_internal(std::string_view mount_point,
                                                      sys::CapId fs_ep, MountFlags flags) noexcept {
  if (fs_ep.is_null() || !rt::vfs::is_valid_mount_flags(flags)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (const auto valid = validate_fs_endpoint(fs_ep); !valid) [[unlikely]] {
    return std::unexpected(valid.error());
  }

  std::array<char, rt::vfs::MAX_PATH> canon_buf{};
  const auto canon_len = rt::vfs::canonicalize_path(mount_point, canon_buf);
  if (!canon_len) [[unlikely]] {
    return std::unexpected(canon_len.error());
  }

  const std::string_view canon{canon_buf.data(), *canon_len};

  rt::LockGuard guard{m_lock};
  return mount_locked(canon, fs_ep, /*owner_badge=*/0, flags);
}

Reply VfsService::handle_rpc(const rt::rpc::Request& req) noexcept {
  const auto op = static_cast<VfsOp>(req.label());
  const std::uint64_t owner = req.badge();

  switch (op) {
    case VfsOp::Mount: {
      const auto body = req.read<rt::vfs::MountReq>();
      const sys::CapId fs_ep = req.cap(0);
      const auto raw_path = body ? body->checked_path() : std::nullopt;
      if (!body || !raw_path || fs_ep.is_null() || !rt::vfs::is_valid_mount_flags(body->flags))
          [[unlikely]] {
        req.release_caps(0);
        return Reply::error(sys::Error::InvalidArgument);
      }

      req.release_caps(1);

      if (const auto valid = validate_fs_endpoint(fs_ep); !valid) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, fs_ep);
        return Reply::error(valid.error());
      }

      std::array<char, rt::vfs::MAX_PATH> canon_buf{};
      const auto canon_len = rt::vfs::canonicalize_path(*raw_path, canon_buf);
      if (!canon_len) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, fs_ep);
        return Reply::error(canon_len.error());
      }

      const std::string_view canon{canon_buf.data(), *canon_len};

      rt::LockGuard guard{m_lock};
      const auto id = mount_locked(canon, fs_ep, owner, body->flags);
      if (!id) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, fs_ep);
        return Reply::error(id.error());
      }

      return Reply::ok(rt::vfs::MountReply{.mount_id = *id});
    }

    case VfsOp::Unmount: {
      req.release_caps(0);
      const auto body = req.read<rt::vfs::UnmountReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      sys::CapId ep_to_close = sys::NULL_CAP;
      {
        rt::LockGuard guard{m_lock};
        MountEntry* m = find_mount_by_id_locked(body->mount_id);
        if (m == nullptr) {
          return Reply::error(sys::Error::NotFound);
        }

        if (owner != 0 && owner != m->owner_badge) [[unlikely]] {
          return Reply::error(sys::Error::AccessDenied);
        }

        m_mounts.erase(*m);
        --m_mount_count;
        ep_to_close = m->fs_ep;
        delete m;
      }

      if (!ep_to_close.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, ep_to_close);
      }

      return Reply::ok();
    }

    case VfsOp::ResolveMount: {
      req.release_caps(0);
      const auto body = req.read<rt::vfs::PathAtReq>();
      const auto raw_path = body ? body->checked_path() : std::nullopt;
      if (!body || !raw_path) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      std::array<char, rt::vfs::MAX_PATH> canon_buf{};
      const auto canon_len = rt::vfs::canonicalize_path(*raw_path, canon_buf);
      if (!canon_len) [[unlikely]] {
        return Reply::error(canon_len.error());
      }

      const std::string_view canon{canon_buf.data(), *canon_len};

      std::uint32_t mount_id = 0;
      MountFlags flags = MountFlags::None;
      std::string_view rel = "/";
      sys::CapId badged = sys::NULL_CAP;

      {
        rt::LockGuard guard{m_lock};
        const MountEntry* m = match_longest_locked(canon);
        if (m == nullptr) {
          return Reply::error(sys::Error::NotFound);
        }

        // Pack mount flags into high badge bits so the FS server enforces ReadOnly/NoExec.
        const std::uint64_t base_badge = (owner != 0) ? owner : rt::registry::ANON_CLIENT_BADGE;
        const std::uint64_t client_badge = rt::vfs::pack_mount_badge(base_badge, m->flags);
        const auto minted =
            sys::cap::mint(sys::NULL_CAP, m->fs_ep, sys::NULL_CAP, CLIENT_FS_RIGHTS, client_badge);
        if (!minted) [[unlikely]] {
          return Reply::error(minted.error());
        }

        badged = *minted;
        mount_id = m->mount_id;
        flags = m->flags;
        rel = rt::vfs::strip_prefix(canon, m->path_view());
      }

      rt::vfs::ResolveMountReply reply{
          .mount_id = mount_id,
          .flags = flags,
          .rel_path_len = static_cast<std::uint16_t>(rel.size()),
      };
      std::memcpy(reply.rel_path.data(), rel.data(), rel.size());

      const std::array<sys::CapTransfer, 1> caps{
          sys::CapTransfer{.src_cap = badged, .rights_mask = CLIENT_FS_RIGHTS, .move = 1},
      };
      return Reply::ok(reply, caps);
    }

    case VfsOp::ReleaseOwner: {
      req.release_caps(0);
      if (owner != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::rpc::OwnerReq>();
      if (!body || body->owner_badge == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      if (m_devtmpfs != nullptr) {
        m_devtmpfs->release_owner(body->owner_badge);
      }

      // Remove mounts owned by the exited process without issuing RPCs to its dead server,
      // and snapshot surviving FS endpoints outside m_lock before fanning out ReleaseOwner.
      ulib::Vector<sys::CapId> surviving_eps{};
      {
        rt::LockGuard guard{m_lock};
        for (MountEntry* m = m_mounts.first(); m != nullptr;) {
          MountEntry* next = MountTree::next(*m);
          if (m->owner_badge == body->owner_badge) {
            m_mounts.erase(*m);
            --m_mount_count;
            if (!m->fs_ep.is_null()) {
              (void)sys::cap::remove(sys::NULL_CAP, m->fs_ep);
            }

            delete m;
          } else if (!m->fs_ep.is_null()) {
            if (const auto dup = sys::cap::copy(sys::NULL_CAP, m->fs_ep, sys::NULL_CAP)) {
              if (!surviving_eps.push_back(*dup)) {
                (void)sys::cap::remove(sys::NULL_CAP, *dup);
              }
            }
          }
          m = next;
        }
      }

      for (const sys::CapId ep : surviving_eps) {
        (void)rt::rpc::call_void(ep, std::to_underlying(FsOp::ReleaseOwner), *body);
        (void)sys::cap::remove(sys::NULL_CAP, ep);
      }

      return Reply::ok();
    }

    case VfsOp::PublishDevice: {
      const auto body = req.read<rt::vfs::PublishDeviceReq>();
      const sys::CapId dev_ep = req.cap(0);
      const auto path = body ? body->checked_path() : std::nullopt;
      if (m_devtmpfs == nullptr || !body || !path || dev_ep.is_null()) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(m_devtmpfs == nullptr ? sys::Error::NotImplemented
                                                  : sys::Error::InvalidArgument);
      }

      req.release_caps(1);

      const auto id = m_devtmpfs->publish_device(owner, *path, dev_ep, body->kind, body->size,
                                                 body->block_size, body->mode);
      if (!id) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, dev_ep);
        return Reply::error(id.error());
      }

      return Reply::ok(rt::vfs::PublishDeviceReply{.dev_id = *id});
    }

    case VfsOp::UnpublishDevice: {
      req.release_caps(0);
      if (m_devtmpfs == nullptr) [[unlikely]] {
        return Reply::error(sys::Error::NotImplemented);
      }

      const auto body = req.read<rt::vfs::UnpublishDeviceReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      const auto res = m_devtmpfs->unpublish_device(owner, body->dev_id);
      return res ? Reply::ok() : Reply::error(res.error());
    }
  }

  req.release_caps(0);
  return Reply::error(sys::Error::InvalidOpcode);
}
}  // namespace user::vfs

#include <array>
#include <bit>
#include <math/maths.hpp>
#include <span>
#include <utility>

#include "sys/syscalls.hpp"
#include "vfs_server/server.hpp"

namespace user::vfs_server {
using rt::rpc::Reply;
using rt::vfs::MountFlags;
using rt::vfs::NodeKind;
using rt::vfs::Rights;

rt::vfs::FsCqe FsServer::process_sqe(RingSlot& r, const rt::vfs::FsSqe& sqe) noexcept {
  rt::vfs::FsCqe cqe{.user_data = sqe.user_data, .status = sys::Error::Success};

  if (sqe.op == rt::vfs::RingOp::Sync) {
    std::uint64_t node_id = 0;
    if (sqe.handle_id != 0) {
      HandleSlot* h =
          (r.last_handle != nullptr && r.last_handle_id == sqe.handle_id) ? r.last_handle : nullptr;
      if (h == nullptr) {
        h = find_handle(r.owner_badge, sqe.handle_id);
        if (h == nullptr) {
          cqe.status = sys::Error::NotFound;
          return cqe;
        }

        r.last_handle_id = sqe.handle_id;
        r.last_handle = h;
      }

      node_id = h->node_id;
    } else if (!rt::vfs::has_right(root_rights(r.badge_flags), Rights::Admin)) [[unlikely]] {
      cqe.status = sys::Error::AccessDenied;
      return cqe;
    }

    const auto res = m_backend.sync(node_id);
    cqe.status = res ? sys::Error::Success : res.error();
    return cqe;
  }

  if (sqe.op != rt::vfs::RingOp::Read && sqe.op != rt::vfs::RingOp::Write) [[unlikely]] {
    cqe.status = sys::Error::InvalidArgument;
    return cqe;
  }

  if (sqe.op == rt::vfs::RingOp::Write && !rt::vfs::is_valid_io_flags(sqe.flags)) [[unlikely]] {
    cqe.status = sys::Error::InvalidArgument;
    return cqe;
  }

  HandleSlot* h =
      (r.last_handle != nullptr && r.last_handle_id == sqe.handle_id) ? r.last_handle : nullptr;
  if (h == nullptr) {
    h = find_handle(r.owner_badge, sqe.handle_id);
    if (h == nullptr) {
      cqe.status = sys::Error::NotFound;
      return cqe;
    }

    r.last_handle_id = sqe.handle_id;
    r.last_handle = h;
  }

  rt::SharedBufferSlot* b =
      (r.last_buf != nullptr && r.last_buf_id == sqe.buf_id) ? r.last_buf : nullptr;
  if (b == nullptr) {
    b = m_buffers.find(r.owner_badge, sqe.buf_id);
    if (b == nullptr) {
      cqe.status = sys::Error::NotFound;
      return cqe;
    }

    r.last_buf_id = sqe.buf_id;
    r.last_buf = b;
  }

  if (h->kind == NodeKind::Directory) [[unlikely]] {
    cqe.status = sys::Error::InvalidArgument;
    return cqe;
  }

  const auto buf_end = ulib::maths::checked_add(sqe.buf_offset, sqe.len);
  if (!buf_end || *buf_end > b->size) [[unlikely]] {
    cqe.status = sys::Error::OutOfBounds;
    return cqe;
  }

  if (sqe.op == rt::vfs::RingOp::Read) {
    if (!rt::vfs::has_right(h->rights, Rights::Read) || !b->writable) [[unlikely]] {
      cqe.status = sys::Error::AccessDenied;
      return cqe;
    }

    const std::span<std::byte> dst{b->ptr + sqe.buf_offset, static_cast<std::size_t>(sqe.len)};
    const auto n = m_backend.read(h->node_id, sqe.file_offset, dst);
    if (!n) [[unlikely]] {
      cqe.status = n.error();
      return cqe;
    }

    cqe.bytes_transferred = *n;
    return cqe;
  }

  if (!rt::vfs::has_right(h->rights, Rights::Write)) [[unlikely]] {
    cqe.status = sys::Error::AccessDenied;
    return cqe;
  }

  const std::span<const std::byte> src{b->ptr + sqe.buf_offset, static_cast<std::size_t>(sqe.len)};
  const auto n = m_backend.write(h->node_id, sqe.file_offset, src, sqe.flags);
  if (!n) [[unlikely]] {
    cqe.status = n.error();
    return cqe;
  }

  cqe.bytes_transferred = *n;
  return cqe;
}

void FsServer::drain_ring(std::size_t idx) noexcept {
  RingSlot& slot = m_rings[idx];
  if (!slot.active) {
    return;
  }

  rt::vfs::FsSqe sqe{};
  bool pushed_any = false;
  std::size_t processed = 0;

  while (true) {
    while (processed < MAX_DRAIN_BATCH) {
      const auto got = slot.ring.try_next_request(sqe);
      if (!got) [[unlikely]] {
        close_ring_slot(idx);
        return;
      }

      if (!*got) {
        break;
      }

      const rt::vfs::FsCqe cqe = process_sqe(slot, sqe);
      const auto done = slot.ring.complete(cqe, false);
      if (!done || !*done) [[unlikely]] {
        close_ring_slot(idx);
        return;
      }

      pushed_any = true;
      ++processed;
    }

    if (pushed_any) {
      slot.ring.flush();
      pushed_any = false;
    }

    if (processed >= MAX_DRAIN_BATCH && !m_self_bell.is_null()) {
      m_requeue_mask |= std::uint32_t{1} << idx;
      (void)sys::ipc::signal(m_self_bell);
      return;
    }

    const auto armed = slot.ring.arm_wakeup(sqe);
    if (!armed) [[unlikely]] {
      close_ring_slot(idx);
      return;
    }

    if (!*armed) {
      return;
    }

    const rt::vfs::FsCqe cqe = process_sqe(slot, sqe);
    const auto done = slot.ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_ring_slot(idx);
      return;
    }

    pushed_any = true;
    ++processed;
  }
}

void FsServer::handle_doorbell(std::uint64_t bits) noexcept {
  constexpr std::uint64_t RING_MASK = (std::uint64_t{1} << MAX_RINGS) - 1;
  std::uint64_t pending = (bits & RING_MASK) | std::exchange(m_requeue_mask, 0);
  while (pending != 0) {
    const auto idx = static_cast<std::size_t>(std::countr_zero(pending));
    pending &= (pending - 1);
    if (idx < MAX_RINGS) {
      drain_ring(idx);
    }
  }
}

Reply FsServer::handle_open_ring(const rt::rpc::Request& req, std::uint64_t owner,
                                 MountFlags badge_flags) noexcept {
  const auto body = req.read<rt::vfs::OpenRingReq>();
  const sys::CapId ring_vmo = req.cap(0);
  const sys::CapId client_bell = req.cap(1);
  constexpr std::size_t min_bytes =
      ulib::maths::align_up(sizeof(rt::vfs::RingLayout), sys::PAGE_SIZE);
  constexpr std::size_t ring_pages = min_bytes / sys::PAGE_SIZE;

  if (m_doorbell_notif.is_null()) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::NotImplemented);
  }

  if (!body || ring_vmo.is_null() || client_bell.is_null() || body->ring_bytes < min_bytes ||
      body->ring_bytes > MAX_BUFFER_BYTES || (body->ring_bytes % sys::PAGE_SIZE) != 0)
      [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  req.release_caps(2);

  OwnerQuota* quota = find_or_create_quota(owner);
  if (quota == nullptr) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(sys::Error::OutOfMemory);
  }

  if (quota->ring_count >= MAX_RINGS_PER_OWNER) [[unlikely]] {
    maybe_prune_quota(quota);
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(sys::Error::QuotaExceeded);
  }

  std::size_t slot_idx = MAX_RINGS;
  for (std::size_t i = 0; i < MAX_RINGS; ++i) {
    if (!m_rings[i].active) {
      slot_idx = i;
      break;
    }
  }

  if (slot_idx == MAX_RINGS) [[unlikely]] {
    maybe_prune_quota(quota);
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(sys::Error::QuotaExceeded);
  }

  const auto mapped = sys::mem::map_object(ring_vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
  if (!mapped) [[unlikely]] {
    maybe_prune_quota(quota);
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(mapped.error());
  }

  RingSlot& slot = m_rings[slot_idx];
  slot.ring_id = alloc_ring_id();
  slot.owner_badge = owner;
  slot.badge_flags = badge_flags;
  slot.last_handle_id = 0;
  slot.last_handle = nullptr;
  slot.last_buf_id = 0;
  slot.last_buf = nullptr;
  slot.ring_vmo = ring_vmo;
  slot.client_bell = client_bell;
  slot.layout = static_cast<rt::vfs::RingLayout*>(*mapped);
  slot.ring = rt::IoRingDriver<rt::vfs::FsSqe, rt::vfs::FsCqe, rt::vfs::RING_CAPACITY>{
      slot.layout, m_doorbell_notif, client_bell};
  slot.active = true;
  ++quota->ring_count;

  rt::vfs::FsSqe pre_queued{};
  const auto armed = slot.ring.arm_wakeup(pre_queued);
  if (!armed) [[unlikely]] {
    close_ring_slot(slot_idx);
    return Reply::error(armed.error());
  }

  if (*armed) {
    const rt::vfs::FsCqe cqe = process_sqe(slot, pre_queued);
    const auto done = slot.ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_ring_slot(slot_idx);
      return Reply::error(done ? sys::Error::InvalidState : done.error());
    }
    slot.ring.flush();
    drain_ring(slot_idx);
    if (!slot.active) [[unlikely]] {
      return Reply::error(sys::Error::InvalidState);
    }
  }

  const std::array<sys::CapTransfer, 1> caps{
      sys::CapTransfer{
          .src_cap = m_doorbell_notif,
          .rights_mask = sys::CapRights::Write,
          .new_badge = std::uint64_t{1} << slot_idx,
      },
  };
  return Reply::ok(rt::vfs::OpenRingReply{.ring_id = slot.ring_id}, caps);
}

Reply FsServer::handle_close_ring(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::RingIdReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  for (std::size_t i = 0; i < MAX_RINGS; ++i) {
    if (m_rings[i].active && m_rings[i].owner_badge == owner &&
        m_rings[i].ring_id == body->ring_id) {
      close_ring_slot(i);
      return Reply::ok();
    }
  }

  return Reply::error(sys::Error::NotFound);
}
}  // namespace user::vfs_server

#include <array>
#include <bit>
#include <limits>
#include <math/maths.hpp>
#include <new>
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

bool FsServer::drain_ring(RingSlot* slot) noexcept {
  rt::vfs::FsSqe sqe{};
  bool pushed_any = false;
  std::size_t processed = 0;

  while (true) {
    while (processed < MAX_DRAIN_BATCH) {
      const auto got = slot->ring.try_next_request(sqe);
      if (!got) [[unlikely]] {
        close_ring(slot);
        return false;
      }

      if (!*got) {
        break;
      }

      const rt::vfs::FsCqe cqe = process_sqe(*slot, sqe);
      const auto done = slot->ring.complete(cqe, false);
      if (!done || !*done) [[unlikely]] {
        close_ring(slot);
        return false;
      }

      pushed_any = true;
      ++processed;
    }

    if (pushed_any) {
      slot->ring.flush();
      pushed_any = false;
    }

    if (processed >= MAX_DRAIN_BATCH && !m_self_bell.is_null()) {
      m_requeue_buckets |= std::uint64_t{1} << slot->bucket;
      (void)sys::ipc::signal(m_self_bell);
      return true;
    }

    const auto armed = slot->ring.arm_wakeup(sqe);
    if (!armed) [[unlikely]] {
      close_ring(slot);
      return false;
    }

    if (!*armed) {
      return true;
    }

    const rt::vfs::FsCqe cqe = process_sqe(*slot, sqe);
    const auto done = slot->ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_ring(slot);
      return false;
    }

    pushed_any = true;
    ++processed;
  }
}

void FsServer::handle_doorbell(std::uint64_t bits) noexcept {
  constexpr std::uint64_t BUCKET_MASK = (std::uint64_t{1} << DOORBELL_BUCKETS) - 1;
  std::uint64_t pending = (bits & BUCKET_MASK) | std::exchange(m_requeue_buckets, 0);
  while (pending != 0) {
    const auto bucket = static_cast<std::size_t>(std::countr_zero(pending));
    pending &= (pending - 1);
    if (bucket >= DOORBELL_BUCKETS) {
      continue;
    }

    for (RingSlot* r = m_doorbell_buckets[bucket]; r != nullptr;) {
      RingSlot* next = r->bucket_next;
      (void)drain_ring(r);
      r = next;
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
      body->ring_bytes > std::numeric_limits<std::size_t>::max() ||
      (body->ring_bytes % sys::PAGE_SIZE) != 0) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  req.release_caps(2);

  auto* slot = new (std::nothrow_t{}) RingSlot{};
  if (slot == nullptr) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(sys::Error::OutOfMemory);
  }

  const auto mapped = sys::mem::map_object(ring_vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
  if (!mapped) [[unlikely]] {
    delete slot;
    (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
    (void)sys::cap::remove(sys::NULL_CAP, client_bell);
    return Reply::error(mapped.error());
  }

  const std::uint32_t ring_id = alloc_ring_id();
  const std::uint8_t bucket = pick_doorbell_bucket();

  slot->ring_id = ring_id;
  slot->owner_badge = owner;
  slot->badge_flags = badge_flags;
  slot->ring_vmo = ring_vmo;
  slot->client_bell = client_bell;
  slot->layout = static_cast<rt::vfs::RingLayout*>(*mapped);
  slot->ring = rt::IoRingDriver<rt::vfs::FsSqe, rt::vfs::FsCqe, rt::vfs::RING_CAPACITY>{
      slot->layout, m_doorbell_notif, client_bell};
  m_rings.insert(*slot);
  link_bucket(*slot, bucket);

  rt::vfs::FsSqe pre_queued{};
  const auto armed = slot->ring.arm_wakeup(pre_queued);
  if (!armed) [[unlikely]] {
    close_ring(slot);
    return Reply::error(armed.error());
  }

  if (*armed) {
    const rt::vfs::FsCqe cqe = process_sqe(*slot, pre_queued);
    const auto done = slot->ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_ring(slot);
      return Reply::error(done ? sys::Error::InvalidState : done.error());
    }
    slot->ring.flush();
    if (!drain_ring(slot)) [[unlikely]] {
      return Reply::error(sys::Error::InvalidState);
    }
  }

  const std::array<sys::CapTransfer, 1> caps{
      sys::CapTransfer{
          .src_cap = m_doorbell_notif,
          .rights_mask = sys::CapRights::Write,
          .new_badge = std::uint64_t{1} << bucket,
      },
  };
  return Reply::ok(rt::vfs::OpenRingReply{.ring_id = ring_id}, caps);
}

Reply FsServer::handle_close_ring(const rt::rpc::Request& req, std::uint64_t owner) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::vfs::RingIdReq>();
  if (!body) [[unlikely]] {
    return Reply::error(body.error());
  }

  RingSlot* r = find_ring(body->ring_id);
  if (r == nullptr || r->owner_badge != owner) {
    return Reply::error(sys::Error::NotFound);
  }

  close_ring(r);
  return Reply::ok();
}
}  // namespace user::vfs_server

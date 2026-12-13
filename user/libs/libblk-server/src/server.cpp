#include "blk_server/server.hpp"

#include <bit>
#include <maths.hpp>
#include <new>
#include <utility>

#include "blk_server/backend.hpp"

namespace user::blk_server {
BlockDriverServer::BlockDriverServer(sys::CapId doorbell_notif) noexcept
    : m_doorbell_notif(doorbell_notif) {}

BlockDriverServer::~BlockDriverServer() noexcept {
  for (QueueSlot& q : m_queues) {
    if (q.active) {
      close_queue(q);
    }
  }

  while (BufferSlot* const b = m_buffers.first()) {
    m_buffers.erase(*b);
    if (b->ptr != nullptr) {
      (void)sys::mem::unmap(b->ptr);
    }

    if (!b->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, b->vmo);
    }

    delete b;
  }

  while (DeviceSlot* const d = m_devices.first()) {
    m_devices.erase(*d);
    delete d;
  }

  m_buffer_count = 0;
  m_device_count = 0;
}

std::uint32_t BlockDriverServer::alloc_device_id() noexcept {
  while (true) {
    const std::uint32_t id = m_next_device_id++;
    if (id != 0 && find_device(id) == nullptr) {
      return id;
    }
  }
}

std::uint32_t BlockDriverServer::alloc_buffer_id(std::uint64_t owner_badge) noexcept {
  while (true) {
    const std::uint32_t id = m_next_buf_id++;
    if (id != 0 && find_buffer(id, owner_badge) == nullptr) {
      return id;
    }
  }
}

std::uint32_t BlockDriverServer::alloc_queue_id() noexcept {
  while (true) {
    const std::uint32_t id = m_next_queue_id++;
    if (id == 0) {
      continue;
    }

    bool busy = false;
    for (const QueueSlot& q : m_queues) {
      if (q.active && q.id == id) {
        busy = true;
        break;
      }
    }

    if (!busy) {
      return id;
    }
  }
}

sys::Result<std::uint32_t> BlockDriverServer::add_backend(BlockBackend& backend) noexcept {
  if (m_device_count >= MAX_DEVICES) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  rt::blk::DeviceInfo info = backend.info();
  if (info.block_size == 0 || !std::has_single_bit(info.block_size)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto* const dev = new (std::nothrow_t{}) DeviceSlot{};
  if (dev == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const std::uint32_t id = alloc_device_id();
  info.device_id = id;
  info.parent_id = 0;

  dev->id = id;
  dev->parent_id = 0;
  dev->backend = &backend;
  dev->start_lba = 0;
  dev->block_count = info.block_count;
  dev->info = info;

  m_devices.insert(*dev);
  ++m_device_count;
  return id;
}

BlockDriverServer::DeviceSlot* BlockDriverServer::find_device(std::uint32_t id) noexcept {
  DeviceSlot* const candidate = m_devices.lower_bound(
      id, [](const DeviceSlot& item, std::uint32_t key) noexcept { return item.id < key; });
  if (candidate != nullptr && candidate->id == id) {
    return candidate;
  }

  return nullptr;
}

BlockDriverServer::BufferSlot* BlockDriverServer::find_buffer(std::uint32_t id,
                                                              std::uint64_t owner_badge) noexcept {
  struct Key {
    std::uint64_t badge;
    std::uint32_t id;
  } const key{owner_badge, id};

  BufferSlot* candidate =
      m_buffers.lower_bound(key, [](const BufferSlot& item, const Key& k) noexcept {
        return item.owner_badge != k.badge ? item.owner_badge < k.badge : item.id < k.id;
      });
  if (candidate != nullptr && candidate->owner_badge == owner_badge && candidate->id == id) {
    return candidate;
  }

  return nullptr;
}

void BlockDriverServer::release_buffer(BufferSlot* buf) noexcept {
  for (QueueSlot& q : m_queues) {
    if (q.active && q.last_buf == buf) {
      q.last_buf = nullptr;
      q.last_buf_id = 0;
    }
  }

  m_buffers.erase(*buf);
  --m_buffer_count;

  if (buf->ptr != nullptr) {
    (void)sys::mem::unmap(buf->ptr);
  }

  if (!buf->vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, buf->vmo);
  }

  delete buf;
}

void BlockDriverServer::close_queue(QueueSlot& slot) noexcept {
  slot.ring = rt::IoRingDriver<rt::blk::SqEntry, rt::blk::CqEntry, rt::blk::RING_CAPACITY>{
      nullptr, sys::NULL_CAP, sys::NULL_CAP};
  slot.device = nullptr;
  slot.last_buf_id = 0;
  slot.last_buf = nullptr;

  if (slot.layout != nullptr) {
    (void)sys::mem::unmap(slot.layout);
    slot.layout = nullptr;
  }

  if (!slot.client_bell.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot.client_bell);
    slot.client_bell = sys::NULL_CAP;
  }

  if (!slot.ring_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot.ring_vmo);
    slot.ring_vmo = sys::NULL_CAP;
  }

  slot.active = false;
}

rt::blk::CqEntry BlockDriverServer::process_sqe(QueueSlot& q,
                                                const rt::blk::SqEntry& sqe) noexcept {
  rt::blk::CqEntry cqe{
      .user_data = sqe.user_data,
      .status = sys::Error::Success,
  };

  DeviceSlot* const dev = q.device;
  if (dev == nullptr || dev->backend == nullptr) [[unlikely]] {
    cqe.status = sys::Error::NotFound;
    return cqe;
  }

  switch (sqe.op) {
    case rt::blk::IoOp::Read:
    case rt::blk::IoOp::Write:
    case rt::blk::IoOp::Flush:
    case rt::blk::IoOp::Discard:
      break;
    default:
      cqe.status = sys::Error::InvalidArgument;
      return cqe;
  }

  if (sqe.op == rt::blk::IoOp::Flush) {
    const auto res = dev->backend->execute(IoRequest{.op = rt::blk::IoOp::Flush});
    cqe.status = res ? sys::Error::Success : res.error();
    return cqe;
  }

  if ((sqe.op == rt::blk::IoOp::Write || sqe.op == rt::blk::IoOp::Discard) &&
      rt::blk::has_flag(dev->info.flags, rt::blk::DeviceFlags::ReadOnly)) [[unlikely]] {
    cqe.status = sys::Error::AccessDenied;
    return cqe;
  }

  if (sqe.count == 0 || sqe.lba > dev->block_count || sqe.count > dev->block_count - sqe.lba)
      [[unlikely]] {
    cqe.status = sys::Error::OutOfBounds;
    return cqe;
  }

  const std::uint64_t phys_lba = dev->start_lba + sqe.lba;
  if (sqe.op == rt::blk::IoOp::Discard) {
    const auto res = dev->backend->execute(IoRequest{
        .op = rt::blk::IoOp::Discard,
        .lba = phys_lba,
        .block_count = sqe.count,
    });

    if (!res) {
      cqe.status = res.error();
    } else {
      cqe.transferred_blocks = *res;
    }

    return cqe;
  }

  const auto mul = ulib::maths::checked_mul<std::uint64_t>(sqe.count, dev->info.block_size);
  if (!mul) [[unlikely]] {
    cqe.status = sys::Error::OutOfBounds;
    return cqe;
  }

  const std::uint64_t byte_len = *mul;
  BufferSlot* buf = (sqe.buf_id != 0 && q.last_buf_id == sqe.buf_id) ? q.last_buf : nullptr;
  if (buf == nullptr) {
    buf = find_buffer(sqe.buf_id, q.owner_badge);
    if (buf == nullptr) [[unlikely]] {
      cqe.status = sys::Error::NotFound;
      return cqe;
    }

    q.last_buf_id = sqe.buf_id;
    q.last_buf = buf;
  }

  // A block Read writes into the client's buffer.
  if (sqe.op == rt::blk::IoOp::Read && !buf->writable) [[unlikely]] {
    cqe.status = sys::Error::AccessDenied;
    return cqe;
  }

  if (sqe.buf_offset > buf->size || byte_len > buf->size - sqe.buf_offset) [[unlikely]] {
    cqe.status = sys::Error::OutOfBounds;
    return cqe;
  }

  const auto res = dev->backend->execute(IoRequest{
      .op = sqe.op,
      .lba = phys_lba,
      .block_count = sqe.count,
      .data = {buf->ptr + sqe.buf_offset, static_cast<std::size_t>(byte_len)},
  });

  if (!res) {
    cqe.status = res.error();
  } else {
    cqe.transferred_blocks = *res;
  }

  return cqe;
}

void BlockDriverServer::drain_queue(std::size_t idx) noexcept {
  QueueSlot& q = m_queues[idx];
  if (!q.active) {
    return;
  }

  rt::blk::SqEntry sqe{};
  bool pushed_any = false;

  while (true) {
    while (true) {
      const auto got = q.ring.try_next_request(sqe);
      if (!got) [[unlikely]] {
        // Peer corrupted shared ring indices. Isolate by closing this queue.
        close_queue(q);
        return;
      }

      if (!*got) {
        break;
      }

      const rt::blk::CqEntry cqe = process_sqe(q, sqe);
      const auto done = q.ring.complete(cqe, false);
      if (!done || !*done) [[unlikely]] {
        close_queue(q);
        return;
      }

      pushed_any = true;
    }

    if (pushed_any) {
      q.ring.flush();
      pushed_any = false;
    }

    const auto armed = q.ring.arm_wakeup(sqe);
    if (!armed) [[unlikely]] {
      close_queue(q);
      return;
    }

    if (!*armed) {
      return;
    }

    const rt::blk::CqEntry cqe = process_sqe(q, sqe);
    const auto done = q.ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_queue(q);
      return;
    }

    pushed_any = true;
  }
}

void BlockDriverServer::handle_doorbell(std::uint64_t bits) noexcept {
  while (bits != 0) {
    const auto idx = static_cast<std::size_t>(std::countr_zero(bits));
    bits &= (bits - 1);
    if (idx < MAX_QUEUES) {
      drain_queue(idx);
    }
  }
}

rt::rpc::Reply BlockDriverServer::handle_rpc(const rt::rpc::Request& req) noexcept {
  using rt::blk::DriverOp;
  using rt::rpc::Reply;

  switch (static_cast<DriverOp>(req.label())) {
    case DriverOp::GetInfo: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::DeviceIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      const DeviceSlot* const dev = find_device(body->device_id);
      if (dev == nullptr) {
        return Reply::error(sys::Error::NotFound);
      }

      return Reply::ok(dev->info);
    }

    case DriverOp::RegisterBuffer: {
      const auto body = req.read<rt::blk::RegisterBufferReq>();
      const sys::CapId vmo = req.cap(0);
      if (!body || vmo.is_null() || body->size_bytes == 0 ||
          (body->size_bytes % rt::blk::PAGE_SIZE) != 0 || body->size_bytes > MAX_BUFFER_BYTES)
          [[unlikely]] {
        req.release_caps(0);
        return Reply::error(sys::Error::InvalidArgument);
      }

      req.release_caps(1);

      if (m_buffer_count >= MAX_BUFFERS) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, vmo);
        return Reply::error(sys::Error::OutOfMemory);
      }

      auto* const slot = new (std::nothrow_t{}) BufferSlot{};
      if (slot == nullptr) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, vmo);
        return Reply::error(sys::Error::OutOfMemory);
      }

      const bool writable = body->writable != 0;
      const auto access = writable ? sys::AccessFlags::ReadWrite : sys::AccessFlags::Read;
      const std::size_t pages = static_cast<std::size_t>(body->size_bytes / rt::blk::PAGE_SIZE);
      const auto mapped = sys::mem::map_object(vmo, access, 0, pages);
      if (!mapped) [[unlikely]] {
        delete slot;
        (void)sys::cap::remove(sys::NULL_CAP, vmo);
        return Reply::error(mapped.error());
      }

      const std::uint32_t id = alloc_buffer_id(req.badge());
      slot->id = id;
      slot->owner_badge = req.badge();
      slot->vmo = vmo;
      slot->ptr = static_cast<std::byte*>(*mapped);
      slot->size = static_cast<std::size_t>(body->size_bytes);
      slot->writable = writable;

      m_buffers.insert(*slot);
      ++m_buffer_count;
      return Reply::ok(rt::blk::BufferReply{.buf_id = id});
    }

    case DriverOp::UnregisterBuffer: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::BufferIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      BufferSlot* const buf = find_buffer(body->buf_id, req.badge());
      if (buf == nullptr) {
        return Reply::error(sys::Error::NotFound);
      }

      release_buffer(buf);
      return Reply::ok();
    }

    case DriverOp::OpenQueue: {
      const auto body = req.read<rt::blk::OpenQueueReq>();
      const sys::CapId ring_vmo = req.cap(0);
      const sys::CapId client_bell = req.cap(1);
      constexpr std::size_t min_bytes =
          ulib::maths::align_up(sizeof(rt::blk::RingLayout), rt::blk::PAGE_SIZE);
      constexpr std::size_t ring_pages = min_bytes / rt::blk::PAGE_SIZE;

      DeviceSlot* const dev = body ? find_device(body->device_id) : nullptr;
      if (!body || ring_vmo.is_null() || client_bell.is_null() || body->ring_bytes < min_bytes ||
          (body->ring_bytes % rt::blk::PAGE_SIZE) != 0 || dev == nullptr) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(dev == nullptr && body && !ring_vmo.is_null() && !client_bell.is_null()
                                ? sys::Error::NotFound
                                : sys::Error::InvalidArgument);
      }

      req.release_caps(2);

      std::size_t slot_idx = MAX_QUEUES;
      for (std::size_t i = 0; i < MAX_QUEUES; ++i) {
        if (!m_queues[i].active) {
          slot_idx = i;
          break;
        }
      }

      if (slot_idx == MAX_QUEUES) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
        (void)sys::cap::remove(sys::NULL_CAP, client_bell);
        return Reply::error(sys::Error::QuotaExceeded);
      }

      const auto mapped =
          sys::mem::map_object(ring_vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
      if (!mapped) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
        (void)sys::cap::remove(sys::NULL_CAP, client_bell);
        return Reply::error(mapped.error());
      }

      auto* const layout = static_cast<rt::blk::RingLayout*>(*mapped);
      const std::uint32_t qid = alloc_queue_id();

      QueueSlot& q = m_queues[slot_idx];
      q = QueueSlot{
          .id = qid,
          .device_id = body->device_id,
          .owner_badge = req.badge(),
          .device = dev,
          .ring_vmo = ring_vmo,
          .client_bell = client_bell,
          .layout = layout,
          .ring = {layout, m_doorbell_notif, client_bell},
          .active = true,
      };

      rt::blk::SqEntry pre_queued{};
      const auto armed = q.ring.arm_wakeup(pre_queued);
      if (!armed) [[unlikely]] {
        close_queue(q);
        return Reply::error(armed.error());
      }

      if (*armed) {
        const rt::blk::CqEntry cqe = process_sqe(q, pre_queued);
        const auto done = q.ring.complete(cqe, false);
        if (!done || !*done) [[unlikely]] {
          close_queue(q);
          return Reply::error(done ? sys::Error::InvalidState : done.error());
        }

        drain_queue(slot_idx);
        if (!q.active) [[unlikely]] {
          return Reply::error(sys::Error::InvalidState);
        }
      }

      const sys::CapTransfer doorbell_cap{
          .src_cap = m_doorbell_notif,
          .rights_mask = sys::CapRights::Write,
          .new_badge = std::uint64_t{1} << slot_idx,
      };
      return Reply::ok(rt::blk::OpenQueueReply{.queue_id = qid}, std::span{&doorbell_cap, 1});
    }

    case DriverOp::CloseQueue: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::QueueIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      for (QueueSlot& q : m_queues) {
        if (q.active && q.id == body->queue_id && q.owner_badge == req.badge()) {
          close_queue(q);
          return Reply::ok();
        }
      }

      return Reply::error(sys::Error::NotFound);
    }

    case DriverOp::CreateSlice: {
      req.release_caps(0);
      if (req.badge() != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::blk::CreateSliceReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      DeviceSlot* const parent = find_device(body->parent_id);
      if (parent == nullptr || parent->parent_id != 0) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      if (body->block_count == 0 || body->start_lba > parent->block_count ||
          body->block_count > parent->block_count - body->start_lba) [[unlikely]] {
        return Reply::error(sys::Error::OutOfBounds);
      }

      if (m_device_count >= MAX_DEVICES) [[unlikely]] {
        return Reply::error(sys::Error::OutOfMemory);
      }

      auto* const slice = new (std::nothrow_t{}) DeviceSlot{};
      if (slice == nullptr) [[unlikely]] {
        return Reply::error(sys::Error::OutOfMemory);
      }

      const std::uint32_t slice_id = alloc_device_id();
      const auto extra_flags =
          static_cast<rt::blk::DeviceFlags>(body->flags) & rt::blk::DeviceFlags::ReadOnly;

      rt::blk::DeviceInfo info = parent->info;
      info.device_id = slice_id;
      info.parent_id = parent->id;
      info.block_count = body->block_count;
      info.flags = info.flags | rt::blk::DeviceFlags::Slice | extra_flags;
      ulib::memcpy(info.name, body->name, rt::blk::MAX_NAME_LEN);
      info.name[rt::blk::MAX_NAME_LEN - 1] = '\0';

      slice->id = slice_id;
      slice->parent_id = parent->id;
      slice->backend = parent->backend;
      slice->start_lba = parent->start_lba + body->start_lba;
      slice->block_count = body->block_count;
      slice->info = info;

      m_devices.insert(*slice);
      ++m_device_count;
      return Reply::ok(rt::blk::SliceReply{.slice_id = slice_id});
    }

    case DriverOp::DestroySlice: {
      req.release_caps(0);
      if (req.badge() != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::blk::DeviceIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      DeviceSlot* const slice = find_device(body->device_id);
      if (slice == nullptr || slice->parent_id == 0) {
        return Reply::error(sys::Error::NotFound);
      }

      for (QueueSlot& q : m_queues) {
        if (q.active && q.device_id == slice->id) {
          close_queue(q);
        }
      }

      m_devices.erase(*slice);
      --m_device_count;
      delete slice;
      return Reply::ok();
    }

    case DriverOp::ReleaseOwner: {
      req.release_caps(0);
      if (req.badge() != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::blk::OwnerReq>();
      if (!body || body->owner_badge == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      for (QueueSlot& q : m_queues) {
        if (q.active && q.owner_badge == body->owner_badge) {
          close_queue(q);
        }
      }

      BufferSlot* b = m_buffers.lower_bound(body->owner_badge,
                                            [](const BufferSlot& item, std::uint64_t key) noexcept {
                                              return item.owner_badge < key;
                                            });
      while (b != nullptr && b->owner_badge == body->owner_badge) {
        BufferSlot* const next = BufferTree::next(*b);
        release_buffer(b);
        b = next;
      }

      return Reply::ok();
    }

    default:
      req.release_caps(0);
      return Reply::error(sys::Error::NotImplemented);
  }
}
}  // namespace user::blk_server

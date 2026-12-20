#include "blk_server/server.hpp"

#include <bit>
#include <containers/vector.hpp>
#include <limits>
#include <math/maths.hpp>
#include <new>
#include <utility>

#include "blk_server/backend.hpp"
#include "rt/cap.hpp"
#include "rt/log.hpp"

namespace user::blk_server {
BlockDriverServer::BlockDriverServer(sys::CapId doorbell_notif) noexcept
    : m_doorbell_notif(doorbell_notif) {}

BlockDriverServer::~BlockDriverServer() noexcept {
  while (QueueSlot* q = m_queues.first()) {
    close_queue(q);
  }

  m_buffers.clear();

  while (DeviceSlot* d = m_devices.first()) {
    m_devices.erase(*d);
    delete d;
  }
}

std::uint32_t BlockDriverServer::alloc_device_id() noexcept {
  while (true) {
    const std::uint32_t id = m_next_device_id++;
    if (id != 0 && find_device(id) == nullptr) {
      return id;
    }
  }
}

BlockDriverServer::QueueSlot* BlockDriverServer::find_queue(std::uint32_t id) noexcept {
  QueueSlot* candidate = m_queues.lower_bound(
      id, [](const QueueSlot& item, std::uint32_t key) noexcept { return item.id < key; });
  return (candidate != nullptr && candidate->id == id) ? candidate : nullptr;
}

std::uint32_t BlockDriverServer::alloc_queue_id() noexcept {
  while (true) {
    const std::uint32_t id = m_next_queue_id++;
    if (id != 0 && find_queue(id) == nullptr) {
      return id;
    }
  }
}

std::uint8_t BlockDriverServer::pick_doorbell_bucket() const noexcept {
  std::size_t best = 0;
  std::size_t best_count = m_bucket_counts[0];
  for (std::size_t i = 0; i < DOORBELL_BUCKETS; ++i) {
    if (m_bucket_counts[i] == 0) {
      return static_cast<std::uint8_t>(i);
    }

    if (m_bucket_counts[i] < best_count) {
      best = i;
      best_count = m_bucket_counts[i];
    }
  }

  return static_cast<std::uint8_t>(best);
}

void BlockDriverServer::link_bucket(QueueSlot& slot, std::uint8_t bucket) noexcept {
  slot.bucket = bucket;
  slot.bucket_prev = nullptr;
  slot.bucket_next = m_doorbell_buckets[bucket];
  if (slot.bucket_next != nullptr) {
    slot.bucket_next->bucket_prev = &slot;
  }

  m_doorbell_buckets[bucket] = &slot;
  ++m_bucket_counts[bucket];
}

void BlockDriverServer::unlink_bucket(QueueSlot& slot) noexcept {
  if (slot.bucket_prev != nullptr) {
    slot.bucket_prev->bucket_next = slot.bucket_next;
  } else {
    m_doorbell_buckets[slot.bucket] = slot.bucket_next;
  }

  if (slot.bucket_next != nullptr) {
    slot.bucket_next->bucket_prev = slot.bucket_prev;
  }

  slot.bucket_prev = nullptr;
  slot.bucket_next = nullptr;
  --m_bucket_counts[slot.bucket];
}

sys::Result<std::uint32_t> BlockDriverServer::add_backend(BlockBackend& backend) noexcept {
  rt::blk::DeviceInfo info = backend.info();
  if (info.block_size == 0 || !std::has_single_bit(info.block_size)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto* dev = new (std::nothrow_t{}) DeviceSlot{};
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
  return id;
}

BlockDriverServer::DeviceSlot* BlockDriverServer::find_device(std::uint32_t id) noexcept {
  DeviceSlot* candidate = m_devices.lower_bound(
      id, [](const DeviceSlot& item, std::uint32_t key) noexcept { return item.id < key; });
  if (candidate != nullptr && candidate->id == id) {
    return candidate;
  }

  return nullptr;
}

void BlockDriverServer::clear_last_buf(const rt::SharedBufferSlot* buf) noexcept {
  for (QueueSlot* q = m_queues.first(); q != nullptr; q = QueueTree::next(*q)) {
    if (q->last_buf == buf) {
      q->last_buf = nullptr;
      q->last_buf_id = 0;
    }
  }
}

void BlockDriverServer::release_buffer(rt::SharedBufferSlot* buf) noexcept {
  clear_last_buf(buf);
  m_buffers.erase(buf);
}

void BlockDriverServer::close_queue(QueueSlot* slot) noexcept {
  unlink_bucket(*slot);
  m_queues.erase(*slot);

  slot->ring = rt::IoRingDriver<rt::blk::SqEntry, rt::blk::CqEntry, rt::blk::RING_CAPACITY>{
      nullptr, sys::NULL_CAP, sys::NULL_CAP};
  slot->device = nullptr;
  slot->last_buf_id = 0;
  slot->last_buf = nullptr;

  if (slot->layout != nullptr) {
    (void)sys::mem::unmap(slot->layout);
    slot->layout = nullptr;
  }

  if (!slot->client_bell.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot->client_bell);
    slot->client_bell = sys::NULL_CAP;
  }

  if (!slot->ring_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot->ring_vmo);
    slot->ring_vmo = sys::NULL_CAP;
  }

  delete slot;
}

rt::blk::CqEntry BlockDriverServer::process_sqe(QueueSlot& q,
                                                const rt::blk::SqEntry& sqe) noexcept {
  rt::blk::CqEntry cqe{
      .user_data = sqe.user_data,
      .status = sys::Error::Success,
  };

  DeviceSlot* dev = q.device;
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

  if (!rt::blk::is_valid_io_flags(sqe.flags)) [[unlikely]] {
    cqe.status = sys::Error::InvalidFlags;
    return cqe;
  }

  if (sqe.op != rt::blk::IoOp::Write && rt::blk::has_flag(sqe.flags, rt::blk::IoFlags::Fua))
      [[unlikely]] {
    cqe.status = sys::Error::InvalidFlags;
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
  rt::SharedBufferSlot* buf =
      (sqe.buf_id != 0 && q.last_buf_id == sqe.buf_id) ? q.last_buf : nullptr;
  if (buf == nullptr) {
    buf = m_buffers.find(q.owner_badge, sqe.buf_id);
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

  const IoRequest req{
      .op = sqe.op,
      .flags = sqe.flags,
      .lba = phys_lba,
      .block_count = sqe.count,
      .data = {buf->ptr + sqe.buf_offset, static_cast<std::size_t>(byte_len)},
      .vmo = buf->vmo,
      .vmo_offset = sqe.buf_offset,
  };

  const auto res = dev->backend->execute(req);
  if (!res) {
    cqe.status = res.error();
  } else {
    cqe.transferred_blocks = *res;
  }

  return cqe;
}

bool BlockDriverServer::drain_queue(QueueSlot* slot) noexcept {
  rt::blk::SqEntry sqe{};
  bool pushed_any = false;

  while (true) {
    while (true) {
      const auto got = slot->ring.try_next_request(sqe);
      if (!got) [[unlikely]] {
        // Peer corrupted shared ring indices. Isolate by closing this queue.
        close_queue(slot);
        return false;
      }

      if (!*got) {
        break;
      }

      const rt::blk::CqEntry cqe = process_sqe(*slot, sqe);
      const auto done = slot->ring.complete(cqe, false);
      if (!done || !*done) [[unlikely]] {
        close_queue(slot);
        return false;
      }

      pushed_any = true;
    }

    if (pushed_any) {
      slot->ring.flush();
      pushed_any = false;
    }

    const auto armed = slot->ring.arm_wakeup(sqe);
    if (!armed) [[unlikely]] {
      close_queue(slot);
      return false;
    }

    if (!*armed) {
      return true;
    }

    const rt::blk::CqEntry cqe = process_sqe(*slot, sqe);
    const auto done = slot->ring.complete(cqe, false);
    if (!done || !*done) [[unlikely]] {
      close_queue(slot);
      return false;
    }

    pushed_any = true;
  }
}

void BlockDriverServer::handle_doorbell(std::uint64_t bits) noexcept {
  while (bits != 0) {
    const auto bucket = static_cast<std::size_t>(std::countr_zero(bits));
    bits &= (bits - 1);
    if (bucket >= DOORBELL_BUCKETS) {
      continue;
    }

    for (QueueSlot* q = m_doorbell_buckets[bucket]; q != nullptr;) {
      QueueSlot* next = q->bucket_next;
      (void)drain_queue(q);
      q = next;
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

      const DeviceSlot* dev = find_device(body->device_id);
      if (dev == nullptr) {
        return Reply::error(sys::Error::NotFound);
      }

      return Reply::ok(dev->info);
    }

    case DriverOp::RegisterBuffer: {
      const auto body = req.read<rt::RegisterBufferReq>();
      const sys::CapId vmo = req.cap(0);
      if (!body || vmo.is_null() || body->size_bytes == 0 ||
          (body->size_bytes % sys::PAGE_SIZE) != 0 ||
          body->size_bytes > std::numeric_limits<std::size_t>::max()) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(sys::Error::InvalidArgument);
      }

      req.release_caps(1);

      const auto inserted =
          m_buffers.insert(req.badge(), vmo, body->size_bytes, body->writable != 0);
      if (!inserted) [[unlikely]] {
        return Reply::error(inserted.error());
      }

      return Reply::ok(rt::BufferReply{.buf_id = (*inserted)->id});
    }

    case DriverOp::UnregisterBuffer: {
      req.release_caps(0);
      const auto body = req.read<rt::BufferIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::SharedBufferSlot* buf = m_buffers.find(req.badge(), body->buf_id);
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
          ulib::maths::align_up(sizeof(rt::blk::RingLayout), sys::PAGE_SIZE);
      constexpr std::size_t ring_pages = min_bytes / sys::PAGE_SIZE;

      DeviceSlot* dev = body ? find_device(body->device_id) : nullptr;
      if (!body || ring_vmo.is_null() || client_bell.is_null() || body->ring_bytes < min_bytes ||
          (body->ring_bytes % sys::PAGE_SIZE) != 0 || dev == nullptr) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(dev == nullptr && body && !ring_vmo.is_null() && !client_bell.is_null()
                                ? sys::Error::NotFound
                                : sys::Error::InvalidArgument);
      }

      req.release_caps(2);

      auto* q = new (std::nothrow_t{}) QueueSlot{};
      if (q == nullptr) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
        (void)sys::cap::remove(sys::NULL_CAP, client_bell);
        return Reply::error(sys::Error::OutOfMemory);
      }

      const auto mapped =
          sys::mem::map_object(ring_vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
      if (!mapped) [[unlikely]] {
        delete q;
        (void)sys::cap::remove(sys::NULL_CAP, ring_vmo);
        (void)sys::cap::remove(sys::NULL_CAP, client_bell);
        return Reply::error(mapped.error());
      }

      auto* layout = static_cast<rt::blk::RingLayout*>(*mapped);
      const std::uint32_t qid = alloc_queue_id();
      const std::uint8_t bucket = pick_doorbell_bucket();

      q->id = qid;
      q->device_id = body->device_id;
      q->owner_badge = req.badge();
      q->device = dev;
      q->ring_vmo = ring_vmo;
      q->client_bell = client_bell;
      q->layout = layout;
      q->ring = rt::IoRingDriver<rt::blk::SqEntry, rt::blk::CqEntry, rt::blk::RING_CAPACITY>{
          layout, m_doorbell_notif, client_bell};
      m_queues.insert(*q);
      link_bucket(*q, bucket);

      rt::blk::SqEntry pre_queued{};
      const auto armed = q->ring.arm_wakeup(pre_queued);
      if (!armed) [[unlikely]] {
        close_queue(q);
        return Reply::error(armed.error());
      }

      if (*armed) {
        const rt::blk::CqEntry cqe = process_sqe(*q, pre_queued);
        const auto done = q->ring.complete(cqe, false);
        if (!done || !*done) [[unlikely]] {
          close_queue(q);
          return Reply::error(done ? sys::Error::InvalidState : done.error());
        }

        q->ring.flush();
        if (!drain_queue(q)) [[unlikely]] {
          return Reply::error(sys::Error::InvalidState);
        }
      }

      const sys::CapTransfer doorbell_cap{
          .src_cap = m_doorbell_notif,
          .rights_mask = sys::CapRights::Write,
          .new_badge = std::uint64_t{1} << bucket,
      };
      return Reply::ok(rt::blk::OpenQueueReply{.queue_id = qid}, std::span{&doorbell_cap, 1});
    }

    case DriverOp::CloseQueue: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::QueueIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      QueueSlot* q = find_queue(body->queue_id);
      if (q == nullptr || q->owner_badge != req.badge()) {
        return Reply::error(sys::Error::NotFound);
      }

      close_queue(q);
      return Reply::ok();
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

      DeviceSlot* parent = find_device(body->parent_id);
      if (parent == nullptr || parent->parent_id != 0) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      if (body->block_count == 0 || body->start_lba > parent->block_count ||
          body->block_count > parent->block_count - body->start_lba) [[unlikely]] {
        return Reply::error(sys::Error::OutOfBounds);
      }

      auto* slice = new (std::nothrow_t{}) DeviceSlot{};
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
      info.partition_index = body->partition_index;
      info.mbr_type = body->mbr_type;
      info.is_gpt = body->is_gpt;
      info.type_guid = body->type_guid;
      info.unique_guid = body->unique_guid;
      std::memcpy(info.name, body->name, rt::blk::MAX_NAME_LEN);
      info.name[rt::blk::MAX_NAME_LEN - 1] = '\0';

      slice->id = slice_id;
      slice->parent_id = parent->id;
      slice->backend = parent->backend;
      slice->start_lba = parent->start_lba + body->start_lba;
      slice->block_count = body->block_count;
      slice->info = info;

      m_devices.insert(*slice);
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

      DeviceSlot* slice = find_device(body->device_id);
      if (slice == nullptr || slice->parent_id == 0) {
        return Reply::error(sys::Error::NotFound);
      }

      for (QueueSlot* q = m_queues.first(); q != nullptr;) {
        QueueSlot* next = QueueTree::next(*q);
        if (q->device_id == slice->id) {
          close_queue(q);
        }

        q = next;
      }

      m_devices.erase(*slice);
      delete slice;
      return Reply::ok();
    }

    case DriverOp::ReleaseOwner: {
      req.release_caps(0);
      if (req.badge() != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::rpc::OwnerReq>();
      if (!body || body->owner_badge == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      for (QueueSlot* q = m_queues.first(); q != nullptr;) {
        QueueSlot* next = QueueTree::next(*q);
        if (q->owner_badge == body->owner_badge) {
          close_queue(q);
        }

        q = next;
      }

      m_buffers.release_owner(
          body->owner_badge, [this](const rt::SharedBufferSlot* b) noexcept { clear_last_buf(b); });

      return Reply::ok();
    }

    default:
      req.release_caps(0);
      return Reply::error(sys::Error::NotImplemented);
  }
}

int serve_driver(std::span<BlockBackend*> backends) noexcept {
  const auto ep_res = sys::cap::create_endpoint();
  const auto doorbell_res = sys::cap::create_notification();
  rt::UniqueCap ep{ep_res ? *ep_res : sys::NULL_CAP};
  rt::UniqueCap doorbell{doorbell_res ? *doorbell_res : sys::NULL_CAP};
  if (!ep || !doorbell) {
    rt::log::error("failed to allocate IPC capabilities");
    return 1;
  }

  BlockDriverServer drv{doorbell.get()};
  ulib::Vector<std::uint32_t> local_ids{};

  for (BlockBackend* b : backends) {
    if (b == nullptr) {
      continue;
    }

    if (const auto id = drv.add_backend(*b)) {
      if (!local_ids.push_back(*id)) {
        rt::log::error("out of memory while collecting backend IDs");
        return 1;
      }
    }
  }

  if (local_ids.empty()) {
    rt::log::error("failed to register any backend slots");
    return 1;
  }

  const auto mgr = rt::blk::ManagerClient::connect();
  if (!mgr) {
    rt::log::error("failed to connect to blk_mgr: {}", sys::to_string(mgr.error()));
    return 1;
  }

  if (const auto reg = mgr->register_driver(ep.get(), local_ids.view()); !reg) {
    rt::log::error("register_driver failed: {}", sys::to_string(reg.error()));
    return 1;
  }

  rt::rpc::Server server{ep.get(), doorbell.get()};
  (void)server.run([&](const rt::rpc::Request& req) noexcept { return drv.handle_rpc(req); },
                   [&](std::uint64_t bits) noexcept { drv.handle_doorbell(bits); });
  return 0;
}
}  // namespace user::blk_server

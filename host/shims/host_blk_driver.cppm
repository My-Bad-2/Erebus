export module erebus.host.blk_driver;

import std;
export import erebus.host.disk;
export import erebus.host.sys_ctrl;
export import erebus.rt;
export import erebus.sys;
export import erebus.svc.orbis;

export namespace host {
// Synchronous in-process block driver serving `rt::blk::DriverOp` and draining `RingLayout` SQEs
// inline on doorbell signal against a `MemDisk`. Allows unmodified `orbis_srv::BlkTransport`,
// `Backend`, `FsServer`, and `OrbisDispatcher` to execute deterministically in one thread.
class HostBlkDriver {
  struct Buffer {
    std::uint32_t id{0};
    user::sys::CapId vmo{user::sys::NULL_CAP};
    std::span<std::byte> view{};
    bool writable{false};
  };

  struct Queue {
    std::uint32_t id{0};
    std::uint16_t dev_id{0};
    user::sys::CapId ring_vmo{user::sys::NULL_CAP};
    user::sys::CapId client_bell{user::sys::NULL_CAP};
    user::sys::CapId driver_bell{user::sys::NULL_CAP};
    user::rt::blk::RingLayout* layout{nullptr};
    std::uint32_t sq_head{0};
    std::uint32_t cq_tail{0};
  };

  MemDisk& m_disk;
  std::vector<Buffer> m_bufs{};
  std::vector<Queue*> m_queues{};
  std::uint32_t m_next_buf_id{1};
  std::uint32_t m_next_queue_id{1};
  user::sys::CapId m_ep{user::sys::NULL_CAP};

  [[nodiscard]] Buffer* find_buf(std::uint32_t id) noexcept {
    for (auto& b : m_bufs) {
      if (b.id == id) {
        return &b;
      }
    }

    return nullptr;
  }

  void drain_queue(Queue& q) noexcept {
    if (q.layout == nullptr) {
      return;
    }

    auto& sq = q.layout->sq;
    auto& cq = q.layout->cq;
    while (true) {
      std::uint32_t tail = sq.tail.load(std::memory_order_acquire);
      if (tail - q.sq_head == 0) {
        break;
      }

      const auto sqe = sq.slots[q.sq_head & sq.MASK];
      ++q.sq_head;
      sq.head.store(q.sq_head, std::memory_order_release);

      user::rt::blk::CqEntry cqe{.user_data = sqe.user_data, .status = user::sys::Error::Success};
      auto* buf = find_buf(sqe.buf_id);
      std::uint32_t sec_sz = m_disk.device_sector_size(q.dev_id);
      std::uint64_t bytes = static_cast<std::uint64_t>(sqe.count) * sec_sz;

      switch (sqe.op) {
        case user::rt::blk::IoOp::Read: {
          if (buf == nullptr || !buf->writable || sqe.buf_offset > buf->view.size() ||
              bytes > buf->view.size() - sqe.buf_offset) {
            cqe.status = user::sys::Error::InvalidArgument;
            break;
          }

          auto r = m_disk.read_device_sectors(
              q.dev_id, sqe.lba, sqe.count,
              buf->view.subspan(sqe.buf_offset, static_cast<std::size_t>(bytes)));
          if (!r) {
            cqe.status = r.error() == orbis::FsError::OutOfBounds ? user::sys::Error::OutOfBounds
                                                                  : user::sys::Error::IoError;
          } else {
            cqe.transferred_blocks = sqe.count;
          }

          break;
        }
        case user::rt::blk::IoOp::Write: {
          if (buf == nullptr || sqe.buf_offset > buf->view.size() ||
              bytes > buf->view.size() - sqe.buf_offset) {
            cqe.status = user::sys::Error::InvalidArgument;
            break;
          }

          bool fua = user::rt::blk::has_flag(sqe.flags, user::rt::blk::IoFlags::Fua);
          auto r = m_disk.write_device_sectors(
              q.dev_id, sqe.lba, sqe.count,
              buf->view.subspan(sqe.buf_offset, static_cast<std::size_t>(bytes)), fua);
          if (!r) {
            cqe.status =
                r.error() == orbis::FsError::ReadOnlyVolume
                    ? user::sys::Error::AccessDenied
                    : (r.error() == orbis::FsError::OutOfBounds ? user::sys::Error::OutOfBounds
                                                                : user::sys::Error::IoError);
          } else {
            cqe.transferred_blocks = sqe.count;
          }

          break;
        }
        case user::rt::blk::IoOp::Flush: {
          auto r = m_disk.flush_device(q.dev_id);
          if (!r) {
            cqe.status = user::sys::Error::IoError;
          }

          break;
        }
        case user::rt::blk::IoOp::Discard: {
          auto r = m_disk.discard_device(q.dev_id, sqe.lba, sqe.count);
          if (!r) {
            cqe.status = user::sys::Error::IoError;
          }

          break;
        }
        default:
          cqe.status = user::sys::Error::InvalidArgument;
          break;
      }

      cq.slots[q.cq_tail & cq.MASK] = cqe;
      ++q.cq_tail;
      cq.tail.store(q.cq_tail, std::memory_order_release);
      if (cq.needs_wakeup.load(std::memory_order_relaxed) && !q.client_bell.is_null()) {
        (void)user::sys::ipc::signal(q.client_bell);
      }
    }
  }

  struct QueueHookCtx {
    HostBlkDriver* self{nullptr};
    Queue* queue{nullptr};
  };
  std::vector<QueueHookCtx*> m_hook_ctxs{};

  static void queue_doorbell_hook(void* raw, std::uint64_t) noexcept {
    auto* ctx = static_cast<QueueHookCtx*>(raw);
    ctx->self->drain_queue(*ctx->queue);
  }

  user::sys::Result<user::sys::Message> handle(const user::sys::Message& req_msg,
                                               user::sys::IpcBuffer* buf) noexcept {
    user::rt::rpc::Request req{req_msg, buf};
    auto op = static_cast<user::rt::blk::DriverOp>(req.label());
    auto make_reply = [buf](user::sys::Error err, std::span<const std::byte> payload = {},
                            std::span<const user::sys::CapId> caps = {}) noexcept
        -> user::sys::Result<user::sys::Message> {
      user::sys::Message msg{};
      std::size_t words = (payload.size() + 7) / 8;
      if (!payload.empty()) {
        std::size_t inl =
            std::min<std::size_t>(payload.size(), user::sys::MsgTag::MAX_INLINE_WORDS * 8);
        std::memcpy(msg.words.data(), payload.data(), inl);
        if (payload.size() > inl && buf != nullptr) {
          std::memcpy(buf->overflow_words.data(), payload.data() + inl, payload.size() - inl);
        }
      }

      if (buf != nullptr) {
        buf->received_cap_count = static_cast<std::uint8_t>(caps.size());
        for (std::size_t i = 0; i < caps.size(); ++i) {
          buf->recv_caps[i] = caps[i];
        }
      }

      msg.tag = user::sys::MsgTag::make(0, static_cast<std::uint8_t>(words),
                                        static_cast<std::uint8_t>(caps.size()),
                                        user::sys::MsgFlags::None, err);
      return msg;
    };

    switch (op) {
      case user::rt::blk::DriverOp::GetInfo: {
        auto body = req.read<user::rt::blk::DeviceIdReq>();
        if (!body || body->device_id == 0 || body->device_id > MemDisk::MAX_DEVICES) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        std::uint16_t idx = static_cast<std::uint16_t>(body->device_id - 1);
        user::rt::blk::DeviceInfo info{};
        info.device_id = body->device_id;
        info.block_size = m_disk.device_sector_size(idx);
        info.block_count = m_disk.device_total_sectors(idx);
        info.flags = user::rt::blk::DeviceFlags::SupportsFlush |
                     user::rt::blk::DeviceFlags::SupportsDiscard |
                     user::rt::blk::DeviceFlags::SupportsFua;
        return make_reply(user::sys::Error::Success, std::as_bytes(std::span{&info, 1}));
      }

      case user::rt::blk::DriverOp::RegisterBuffer: {
        auto body = req.read<user::rt::RegisterBufferReq>();
        user::sys::CapId vmo = req.cap(0);
        if (!body || vmo.is_null()) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        auto view = host::sys_ctrl::vmo_bytes(vmo);
        if (view.empty() || body->size_bytes > view.size()) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        auto copy = user::sys::cap::copy(user::sys::NULL_CAP, vmo, user::sys::NULL_CAP);
        if (!copy) {
          return make_reply(copy.error());
        }

        std::uint32_t id = m_next_buf_id++;
        m_bufs.push_back(Buffer{
            .id = id,
            .vmo = *copy,
            .view = view.first(static_cast<std::size_t>(body->size_bytes)),
            .writable = body->writable != 0,
        });
        user::rt::BufferReply rep{.buf_id = id};
        return make_reply(user::sys::Error::Success, std::as_bytes(std::span{&rep, 1}));
      }

      case user::rt::blk::DriverOp::UnregisterBuffer: {
        auto body = req.read<user::rt::BufferIdReq>();
        if (!body) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        for (auto it = m_bufs.begin(); it != m_bufs.end(); ++it) {
          if (it->id == body->buf_id) {
            (void)user::sys::cap::remove(user::sys::NULL_CAP, it->vmo);
            m_bufs.erase(it);
            return make_reply(user::sys::Error::Success);
          }
        }

        return make_reply(user::sys::Error::NotFound);
      }

      case user::rt::blk::DriverOp::OpenQueue: {
        auto body = req.read<user::rt::blk::OpenQueueReq>();
        user::sys::CapId ring_vmo = req.cap(0);
        user::sys::CapId client_bell = req.cap(1);
        if (!body || body->device_id == 0 || body->device_id > MemDisk::MAX_DEVICES ||
            ring_vmo.is_null() || client_bell.is_null()) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        auto ring_view = host::sys_ctrl::vmo_bytes(ring_vmo);
        if (ring_view.size() < sizeof(user::rt::blk::RingLayout)) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        auto rv_copy = user::sys::cap::copy(user::sys::NULL_CAP, ring_vmo, user::sys::NULL_CAP);
        auto cb_copy = user::sys::cap::copy(user::sys::NULL_CAP, client_bell, user::sys::NULL_CAP);
        auto dbell = user::sys::cap::create_notification();
        auto dbell_ret =
            dbell ? user::sys::cap::copy(user::sys::NULL_CAP, *dbell, user::sys::NULL_CAP)
                  : std::unexpected(dbell.error());
        if (!rv_copy || !cb_copy || !dbell || !dbell_ret) {
          if (rv_copy) {
            (void)user::sys::cap::remove(user::sys::NULL_CAP, *rv_copy);
          }

          if (cb_copy) {
            (void)user::sys::cap::remove(user::sys::NULL_CAP, *cb_copy);
          }

          if (dbell) {
            (void)user::sys::cap::remove(user::sys::NULL_CAP, *dbell);
          }

          return make_reply(user::sys::Error::OutOfMemory);
        }

        auto* q = new Queue{};
        q->id = m_next_queue_id++;
        q->dev_id = static_cast<std::uint16_t>(body->device_id - 1);
        q->ring_vmo = *rv_copy;
        q->client_bell = *cb_copy;
        q->driver_bell = *dbell;
        q->layout = reinterpret_cast<user::rt::blk::RingLayout*>(ring_view.data());
        // Keep SQ wakeup armed so single-threaded callers flush straight into drain_queue().
        q->layout->sq.needs_wakeup.store(true, std::memory_order_release);
        m_queues.push_back(q);

        auto* hctx = new QueueHookCtx{.self = this, .queue = q};
        m_hook_ctxs.push_back(hctx);
        host::sys_ctrl::register_notif_hook(*dbell, &HostBlkDriver::queue_doorbell_hook, hctx);

        user::rt::blk::OpenQueueReply rep{.queue_id = q->id};
        std::array<user::sys::CapId, 1> caps{*dbell_ret};
        return make_reply(user::sys::Error::Success, std::as_bytes(std::span{&rep, 1}), caps);
      }

      case user::rt::blk::DriverOp::CloseQueue: {
        auto body = req.read<user::rt::blk::QueueIdReq>();
        if (!body) {
          return make_reply(user::sys::Error::InvalidArgument);
        }

        for (auto it = m_queues.begin(); it != m_queues.end(); ++it) {
          if ((*it)->id == body->queue_id) {
            Queue* q = *it;
            m_queues.erase(it);
            for (auto hit = m_hook_ctxs.begin(); hit != m_hook_ctxs.end(); ++hit) {
              if ((*hit)->queue == q) {
                delete *hit;
                m_hook_ctxs.erase(hit);
                break;
              }
            }

            (void)user::sys::cap::remove(user::sys::NULL_CAP, q->driver_bell);
            (void)user::sys::cap::remove(user::sys::NULL_CAP, q->client_bell);
            (void)user::sys::cap::remove(user::sys::NULL_CAP, q->ring_vmo);
            delete q;
            return make_reply(user::sys::Error::Success);
          }
        }

        return make_reply(user::sys::Error::NotFound);
      }

      default:
        return make_reply(user::sys::Error::InvalidOpcode);
    }
  }

  static user::sys::Result<user::sys::Message> rpc_thunk(void* ctx, const user::sys::Message& req,
                                                         user::sys::IpcBuffer* buf) noexcept {
    return static_cast<HostBlkDriver*>(ctx)->handle(req, buf);
  }

 public:
  explicit HostBlkDriver(MemDisk& disk) noexcept : m_disk(disk) {}

  ~HostBlkDriver() noexcept { shutdown(); }

  HostBlkDriver(const HostBlkDriver&) = delete;
  HostBlkDriver& operator=(const HostBlkDriver&) = delete;

  void shutdown() noexcept {
    for (auto* h : m_hook_ctxs) {
      delete h;
    }

    m_hook_ctxs.clear();

    for (auto* q : m_queues) {
      (void)user::sys::cap::remove(user::sys::NULL_CAP, q->driver_bell);
      (void)user::sys::cap::remove(user::sys::NULL_CAP, q->client_bell);
      (void)user::sys::cap::remove(user::sys::NULL_CAP, q->ring_vmo);
      delete q;
    }

    m_queues.clear();

    for (auto& b : m_bufs) {
      (void)user::sys::cap::remove(user::sys::NULL_CAP, b.vmo);
    }

    m_bufs.clear();

    if (!m_ep.is_null()) {
      (void)user::sys::cap::remove(user::sys::NULL_CAP, m_ep);
      m_ep = user::sys::NULL_CAP;
    }
  }

  [[nodiscard]] user::sys::Result<user::orbis_srv::BlkTransport> open_transport(
      std::uint16_t dev_index = 0,
      std::size_t io_window = user::orbis_srv::BlkTransport::DEFAULT_IO_WINDOW_BYTES) noexcept {
    if (m_ep.is_null()) {
      auto ep = user::sys::cap::create_endpoint();
      if (!ep) {
        return std::unexpected(ep.error());
      }

      m_ep = *ep;
      host::sys_ctrl::register_endpoint_handler(m_ep, &HostBlkDriver::rpc_thunk, this);
    }

    auto client_ep =
        user::sys::cap::mint(user::sys::NULL_CAP, m_ep, user::sys::NULL_CAP,
                             user::sys::CapRights::ClientCall | user::sys::CapRights::Grant, 1);
    if (!client_ep) {
      return std::unexpected(client_ep.error());
    }

    user::rt::blk::DeviceInfo info{};
    info.device_id = static_cast<std::uint32_t>(dev_index + 1);
    info.block_size = m_disk.device_sector_size(dev_index);
    info.block_count = m_disk.device_total_sectors(dev_index);
    info.flags = user::rt::blk::DeviceFlags::SupportsFlush |
                 user::rt::blk::DeviceFlags::SupportsDiscard |
                 user::rt::blk::DeviceFlags::SupportsFua;
    return user::orbis_srv::BlkTransport::open(
        user::rt::blk::OpenedDevice{
            .driver_ep = *client_ep,
            .local_device_id = info.device_id,
            .info = info,
        },
        io_window);
  }
};
}  // namespace host

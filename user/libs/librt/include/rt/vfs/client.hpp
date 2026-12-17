#pragma once

#include <string.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <new>
#include <span>
#include <string_view>
#include <utility>

#include "rt/io_ring.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "rt/vfs/path.hpp"
#include "rt/vfs/types.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::vfs {
// Direct 1-hop client for any filesystem server implementing erebus.vfs.fs.v1.
class FsClient {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr FsClient() noexcept = default;
  explicit constexpr FsClient(sys::CapId endpoint) noexcept : m_ep(endpoint) {}

  [[nodiscard]] constexpr sys::CapId endpoint() const noexcept { return m_ep; }
  [[nodiscard]] constexpr bool valid() const noexcept { return !m_ep.is_null(); }

  [[nodiscard]] sys::Result<OpenOutcome> open(
      std::string_view rel_path, Rights rights = Rights::Read | Rights::Stat,
      OpenDisposition disposition = OpenDisposition::OpenExisting, ShareMode share = ShareMode::All,
      std::uint32_t dir_handle = 0, std::uint32_t mode = 0644) const noexcept {
    if (rel_path.empty() || rel_path.size() > MAX_PATH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    OpenReq req{
        .dir_handle = dir_handle,
        .rights = rights,
        .disposition = disposition,
        .share = share,
        .path_len = static_cast<std::uint16_t>(rel_path.size()),
        .mode = mode,
    };
    ulib::memcpy(req.path.data(), rel_path.data(), rel_path.size());

    auto reader = rpc::call_raw(m_ep, std::to_underlying(FsOp::Open), req);
    if (!reader) [[unlikely]] {
      return std::unexpected(reader.error());
    }

    const auto body = reader->read<OpenReply>();
    if (!body) [[unlikely]] {
      reader->release_caps(0);
      return std::unexpected(body.error());
    }

    OpenOutcome out{
        .status = body->status,
        .handle_id = body->handle_id,
        .reparse_flags = body->reparse_flags,
        .reparse_len = body->reparse_len,
        .stat = body->stat,
        .reparse_path = body->reparse_path,
    };

    if (body->status == OpenStatus::Reparse || body->status == OpenStatus::Service) {
      out.cap = reader->cap(0);
      if (out.cap.is_null()) [[unlikely]] {
        reader->release_caps(0);
        return std::unexpected(sys::Error::InvalidState);
      }

      if (body->status == OpenStatus::Reparse && !body->checked_reparse()) [[unlikely]] {
        reader->release_caps(0);
        return std::unexpected(sys::Error::InvalidState);
      }

      reader->release_caps(1);
    } else {
      reader->release_caps(0);
    }

    return out;
  }

  [[nodiscard]] sys::Result<void> close(std::uint32_t handle_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(FsOp::Close), HandleReq{.handle_id = handle_id});
  }

  [[nodiscard]] sys::Result<Stat> stat_handle(std::uint32_t handle_id) const noexcept {
    return rpc::call<Stat>(m_ep, std::to_underlying(FsOp::StatHandle),
                           HandleReq{.handle_id = handle_id});
  }

  [[nodiscard]] sys::Result<Stat> stat_path(std::string_view rel_path,
                                            std::uint32_t dir_handle = 0) const noexcept {
    const auto req = PathAtReq::from(dir_handle, rel_path);
    if (!req) [[unlikely]] {
      return std::unexpected(req.error());
    }

    return rpc::call<Stat>(m_ep, std::to_underlying(FsOp::StatPath), *req);
  }

  [[nodiscard]] sys::Result<std::size_t> read_inline(std::uint32_t handle_id, std::uint64_t offset,
                                                     std::span<std::byte> out) const noexcept {
    if (out.empty()) {
      return 0;
    }

    const std::size_t req_len = std::min(out.size(), MAX_INLINE_IO);
    const auto reply = rpc::call<ReadInlineReply>(m_ep, std::to_underlying(FsOp::ReadInline),
                                                  ReadInlineReq{
                                                      .handle_id = handle_id,
                                                      .len = static_cast<std::uint32_t>(req_len),
                                                      .offset = offset,
                                                  });
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->bytes_read > req_len) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    if (reply->bytes_read > 0) {
      ulib::memcpy(out.data(), reply->data.data(), reply->bytes_read);
    }

    return static_cast<std::size_t>(reply->bytes_read);
  }

  [[nodiscard]] sys::Result<std::size_t> write_inline(
      std::uint32_t handle_id, std::uint64_t offset, std::span<const std::byte> in,
      IoFlags flags = IoFlags::None) const noexcept {
    if (in.empty()) {
      return 0;
    }

    const std::size_t chunk = std::min(in.size(), MAX_INLINE_IO);
    WriteInlineReq req{
        .handle_id = handle_id,
        .len = static_cast<std::uint32_t>(chunk),
        .offset = offset,
        .flags = flags,
    };
    ulib::memcpy(req.data.data(), in.data(), chunk);

    const auto reply = rpc::call<IoReply>(m_ep, std::to_underlying(FsOp::WriteInline), req);
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->bytes_transferred > chunk) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return static_cast<std::size_t>(reply->bytes_transferred);
  }

  [[nodiscard]] sys::Result<std::uint32_t> register_buffer(sys::CapId vmo, std::uint64_t size_bytes,
                                                           bool writable) const noexcept {
    sys::CapRights rights =
        writable ? (sys::CapRights::Read | sys::CapRights::Write) : sys::CapRights::Read;
    const std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{.src_cap = vmo, .rights_mask = rights},
    };

    const auto reply =
        rpc::call<BufferReply>(m_ep, std::to_underlying(FsOp::RegisterBuffer),
                               RegisterBufferReq{
                                   .size_bytes = size_bytes,
                                   .writable = static_cast<std::uint8_t>(writable ? 1u : 0u),
                               },
                               caps);
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->buf_id == 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return reply->buf_id;
  }

  [[nodiscard]] sys::Result<void> unregister_buffer(std::uint32_t buf_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(FsOp::UnregisterBuffer),
                          BufferIdReq{.buf_id = buf_id});
  }

  [[nodiscard]] sys::Result<std::uint64_t> read_vmo(std::uint32_t handle_id, std::uint32_t buf_id,
                                                    std::uint64_t file_offset,
                                                    std::uint64_t buf_offset,
                                                    std::uint64_t len) const noexcept {
    const auto reply = rpc::call<IoReply>(m_ep, std::to_underlying(FsOp::ReadVmo),
                                          VmoIoReq{
                                              .handle_id = handle_id,
                                              .buf_id = buf_id,
                                              .file_offset = file_offset,
                                              .buf_offset = buf_offset,
                                              .len = len,
                                          });
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->bytes_transferred > len) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return reply->bytes_transferred;
  }

  [[nodiscard]] sys::Result<std::uint64_t> write_vmo(std::uint32_t handle_id, std::uint32_t buf_id,
                                                     std::uint64_t file_offset,
                                                     std::uint64_t buf_offset, std::uint64_t len,
                                                     IoFlags flags = IoFlags::None) const noexcept {
    const auto reply = rpc::call<IoReply>(m_ep, std::to_underlying(FsOp::WriteVmo),
                                          VmoIoReq{
                                              .handle_id = handle_id,
                                              .buf_id = buf_id,
                                              .file_offset = file_offset,
                                              .buf_offset = buf_offset,
                                              .len = len,
                                              .flags = flags,
                                          });
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->bytes_transferred > len) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return reply->bytes_transferred;
  }

  [[nodiscard]] sys::Result<OpenedRing> open_ring(sys::CapId ring_vmo, std::uint64_t ring_bytes,
                                                  sys::CapId client_bell) const noexcept {
    const std::array<sys::CapTransfer, 2> caps{
        sys::CapTransfer{.src_cap = ring_vmo,
                         .rights_mask = sys::CapRights::Read | sys::CapRights::Write},
        sys::CapTransfer{.src_cap = client_bell, .rights_mask = sys::CapRights::Write},
    };
    auto reader = rpc::call_raw(m_ep, std::to_underlying(FsOp::OpenRing),
                                OpenRingReq{.ring_bytes = ring_bytes}, caps);
    if (!reader) [[unlikely]] {
      return std::unexpected(reader.error());
    }

    const auto body = reader->read<OpenRingReply>();
    const sys::CapId server_bell = reader->cap(0);
    if (!body || server_bell.is_null() || body->ring_id == 0) [[unlikely]] {
      if (body && body->ring_id != 0) {
        (void)close_ring(body->ring_id);
      }
      reader->release_caps(0);
      return std::unexpected(sys::Error::InvalidState);
    }

    reader->release_caps(1);
    return OpenedRing{.ring_id = body->ring_id, .server_bell = server_bell};
  }

  [[nodiscard]] sys::Result<void> close_ring(std::uint32_t ring_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(FsOp::CloseRing), RingIdReq{.ring_id = ring_id});
  }

  [[nodiscard]] sys::Result<void> truncate(std::uint32_t handle_id,
                                           std::uint64_t new_size) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(FsOp::Truncate),
                          TruncateReq{.handle_id = handle_id, .new_size = new_size});
  }

  [[nodiscard]] sys::Result<ReadDirReply> readdir(
      std::uint32_t handle_id, std::uint64_t cursor,
      std::uint32_t max_entries = MAX_READDIR_BATCH) const noexcept {
    const std::uint32_t req_max = std::min<std::uint32_t>(max_entries, MAX_READDIR_BATCH);
    const auto reply = rpc::call<ReadDirReply>(m_ep, std::to_underlying(FsOp::ReadDir),
                                               ReadDirReq{
                                                   .handle_id = handle_id,
                                                   .max_entries = req_max,
                                                   .cursor = cursor,
                                               });
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    if (reply->count > req_max) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return reply;
  }

  [[nodiscard]] sys::Result<void> mkdir(std::string_view rel_path, std::uint32_t dir_handle = 0,
                                        std::uint32_t mode = 0755) const noexcept {
    if (rel_path.empty() || rel_path.size() > MAX_PATH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    MkdirReq req{
        .dir_handle = dir_handle,
        .mode = mode,
        .path_len = static_cast<std::uint16_t>(rel_path.size()),
    };
    ulib::memcpy(req.path.data(), rel_path.data(), rel_path.size());
    return rpc::call_void(m_ep, std::to_underlying(FsOp::Mkdir), req);
  }

  [[nodiscard]] sys::Result<void> unlink(std::string_view rel_path,
                                         std::uint32_t dir_handle = 0) const noexcept {
    const auto req = PathAtReq::from(dir_handle, rel_path);
    if (!req) [[unlikely]] {
      return std::unexpected(req.error());
    }

    return rpc::call_void(m_ep, std::to_underlying(FsOp::Unlink), *req);
  }

  [[nodiscard]] sys::Result<void> rename(std::string_view old_path, std::string_view new_path,
                                         std::uint32_t old_dir = 0,
                                         std::uint32_t new_dir = 0) const noexcept {
    if (old_path.empty() || new_path.empty() || old_path.size() > MAX_PATH ||
        new_path.size() > MAX_PATH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    RenameReq req{
        .old_dir_handle = old_dir,
        .new_dir_handle = new_dir,
        .old_len = static_cast<std::uint16_t>(old_path.size()),
        .new_len = static_cast<std::uint16_t>(new_path.size()),
    };
    ulib::memcpy(req.old_path.data(), old_path.data(), old_path.size());
    ulib::memcpy(req.new_path.data(), new_path.data(), new_path.size());
    return rpc::call_void(m_ep, std::to_underlying(FsOp::Rename), req);
  }

  [[nodiscard]] sys::Result<void> sync(std::uint32_t handle_id = 0) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(FsOp::Sync), HandleReq{.handle_id = handle_id});
  }

  [[nodiscard]] sys::Result<BackingVmo> get_backing_vmo(
      std::uint32_t handle_id, Rights requested_rights = Rights::Read) const noexcept {
    auto reader = rpc::call_raw(m_ep, std::to_underlying(FsOp::GetBackingVmo),
                                GetBackingVmoReq{
                                    .handle_id = handle_id,
                                    .requested_rights = requested_rights,
                                });
    if (!reader) [[unlikely]] {
      return std::unexpected(reader.error());
    }

    const auto body = reader->read<GetBackingVmoReply>();
    const sys::CapId vmo = reader->cap(0);
    if (!body || vmo.is_null() || body->vmo_pages == 0) [[unlikely]] {
      reader->release_caps(0);
      return std::unexpected(sys::Error::InvalidState);
    }

    reader->release_caps(1);
    return BackingVmo{
        .vmo = vmo,
        .file_size = body->file_size,
        .vmo_pages = body->vmo_pages,
    };
  }

  [[nodiscard]] sys::Result<FsInfoReply> fs_info() const noexcept {
    return rpc::call<FsInfoReply>(m_ep, std::to_underlying(FsOp::FsInfo));
  }
};

// RAII registered VMO buffer for Mode 2 (ReadVmo/WriteVmo) and Mode 3 (RingSession) I/O.
class SharedBuffer {
  sys::CapId m_fs_ep{sys::NULL_CAP};
  std::uint32_t m_buf_id{0};
  sys::CapId m_vmo{sys::NULL_CAP};
  std::byte* m_ptr{nullptr};
  std::size_t m_size{0};

  SharedBuffer(sys::CapId fs_ep, std::uint32_t buf_id, sys::CapId vmo, std::byte* ptr,
               std::size_t size) noexcept
      : m_fs_ep(fs_ep), m_buf_id(buf_id), m_vmo(vmo), m_ptr(ptr), m_size(size) {}

 public:
  constexpr SharedBuffer() noexcept = default;
  SharedBuffer(const SharedBuffer&) = delete;
  SharedBuffer& operator=(const SharedBuffer&) = delete;

  SharedBuffer(SharedBuffer&& other) noexcept
      : m_fs_ep(std::exchange(other.m_fs_ep, sys::NULL_CAP)),
        m_buf_id(std::exchange(other.m_buf_id, 0)),
        m_vmo(std::exchange(other.m_vmo, sys::NULL_CAP)),
        m_ptr(std::exchange(other.m_ptr, nullptr)),
        m_size(std::exchange(other.m_size, 0)) {}

  SharedBuffer& operator=(SharedBuffer&& other) noexcept {
    if (this != &other) {
      close();
      m_fs_ep = std::exchange(other.m_fs_ep, sys::NULL_CAP);
      m_buf_id = std::exchange(other.m_buf_id, 0);
      m_vmo = std::exchange(other.m_vmo, sys::NULL_CAP);
      m_ptr = std::exchange(other.m_ptr, nullptr);
      m_size = std::exchange(other.m_size, 0);
    }

    return *this;
  }

  ~SharedBuffer() noexcept { close(); }

  [[nodiscard]] static sys::Result<SharedBuffer> create(sys::CapId fs_ep, std::size_t size_bytes,
                                                        bool writable = true) noexcept {
    if (fs_ep.is_null() || size_bytes == 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const auto aligned = ulib::maths::align_up_checked(size_bytes, sys::PAGE_SIZE);
    if (!aligned) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const auto vmo = sys::cap::create_vmo(*aligned);
    if (!vmo) [[unlikely]] {
      return std::unexpected(vmo.error());
    }

    const std::size_t pages = *aligned / sys::PAGE_SIZE;
    const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, pages);
    if (!mapped) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(mapped.error());
    }

    const auto buf_id = FsClient{fs_ep}.register_buffer(*vmo, *aligned, writable);
    if (!buf_id) [[unlikely]] {
      (void)sys::mem::unmap(*mapped);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(buf_id.error());
    }

    return SharedBuffer{fs_ep, *buf_id, *vmo, static_cast<std::byte*>(*mapped), *aligned};
  }

  void close() noexcept {
    if (!m_fs_ep.is_null() && m_buf_id != 0) {
      (void)FsClient{m_fs_ep}.unregister_buffer(m_buf_id);
      m_buf_id = 0;
    }

    if (m_ptr != nullptr) {
      (void)sys::mem::unmap(m_ptr);
      m_ptr = nullptr;
    }

    if (!m_vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
      m_vmo = sys::NULL_CAP;
    }

    m_fs_ep = sys::NULL_CAP;
    m_size = 0;
  }

  [[nodiscard]] constexpr bool valid() const noexcept {
    return m_ptr != nullptr && m_buf_id != 0 && !m_fs_ep.is_null();
  }

  [[nodiscard]] constexpr std::uint32_t buf_id() const noexcept { return m_buf_id; }
  [[nodiscard]] constexpr sys::CapId vmo() const noexcept { return m_vmo; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return m_size; }
  [[nodiscard]] constexpr std::span<std::byte> bytes() noexcept { return {m_ptr, m_size}; }
  [[nodiscard]] constexpr std::span<const std::byte> bytes() const noexcept {
    return {m_ptr, m_size};
  }
};

// RAII Mode 3 async IoRing session against an erebus.vfs.fs.v1 server.
class RingSession {
  sys::CapId m_fs_ep{sys::NULL_CAP};
  std::uint32_t m_ring_id{0};
  sys::CapId m_ring_vmo{sys::NULL_CAP};
  RingLayout* m_layout{nullptr};
  sys::CapId m_client_bell{sys::NULL_CAP};
  sys::CapId m_server_bell{sys::NULL_CAP};
  IoRingClient<FsSqe, FsCqe, RING_CAPACITY> m_ring{nullptr, sys::NULL_CAP, sys::NULL_CAP};

  RingSession(sys::CapId fs_ep, std::uint32_t ring_id, sys::CapId ring_vmo, RingLayout* layout,
              sys::CapId client_bell, sys::CapId server_bell) noexcept
      : m_fs_ep(fs_ep),
        m_ring_id(ring_id),
        m_ring_vmo(ring_vmo),
        m_layout(layout),
        m_client_bell(client_bell),
        m_server_bell(server_bell),
        m_ring(layout, server_bell, client_bell) {}

 public:
  RingSession() noexcept = default;
  RingSession(const RingSession&) = delete;
  RingSession& operator=(const RingSession&) = delete;

  RingSession(RingSession&& other) noexcept
      : m_fs_ep(std::exchange(other.m_fs_ep, sys::NULL_CAP)),
        m_ring_id(std::exchange(other.m_ring_id, 0)),
        m_ring_vmo(std::exchange(other.m_ring_vmo, sys::NULL_CAP)),
        m_layout(std::exchange(other.m_layout, nullptr)),
        m_client_bell(std::exchange(other.m_client_bell, sys::NULL_CAP)),
        m_server_bell(std::exchange(other.m_server_bell, sys::NULL_CAP)),
        m_ring(m_layout, m_server_bell, m_client_bell) {}

  RingSession& operator=(RingSession&& other) noexcept {
    if (this != &other) {
      close();
      m_fs_ep = std::exchange(other.m_fs_ep, sys::NULL_CAP);
      m_ring_id = std::exchange(other.m_ring_id, 0);
      m_ring_vmo = std::exchange(other.m_ring_vmo, sys::NULL_CAP);
      m_layout = std::exchange(other.m_layout, nullptr);
      m_client_bell = std::exchange(other.m_client_bell, sys::NULL_CAP);
      m_server_bell = std::exchange(other.m_server_bell, sys::NULL_CAP);
      m_ring = IoRingClient<FsSqe, FsCqe, RING_CAPACITY>{m_layout, m_server_bell, m_client_bell};
    }

    return *this;
  }

  ~RingSession() noexcept { close(); }

  [[nodiscard]] constexpr bool is_open() const noexcept {
    return m_layout != nullptr && m_ring_id != 0;
  }

  [[nodiscard]] constexpr std::uint32_t ring_id() const noexcept { return m_ring_id; }

  void close() noexcept {
    m_ring = IoRingClient<FsSqe, FsCqe, RING_CAPACITY>{nullptr, sys::NULL_CAP, sys::NULL_CAP};

    if (!m_fs_ep.is_null() && m_ring_id != 0) {
      (void)FsClient{m_fs_ep}.close_ring(m_ring_id);
      m_ring_id = 0;
    }

    if (m_layout != nullptr) {
      (void)sys::mem::unmap(m_layout);
      m_layout = nullptr;
    }

    if (!m_server_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_server_bell);
      m_server_bell = sys::NULL_CAP;
    }

    if (!m_client_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_client_bell);
      m_client_bell = sys::NULL_CAP;
    }

    if (!m_ring_vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_ring_vmo);
      m_ring_vmo = sys::NULL_CAP;
    }

    m_fs_ep = sys::NULL_CAP;
  }

  [[nodiscard]] static sys::Result<RingSession> open(sys::CapId fs_ep) noexcept {
    if (fs_ep.is_null()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    constexpr std::size_t ring_bytes = ulib::maths::align_up(sizeof(RingLayout), sys::PAGE_SIZE);
    constexpr std::size_t ring_pages = ring_bytes / sys::PAGE_SIZE;

    const auto vmo = sys::cap::create_vmo(ring_bytes);
    if (!vmo) [[unlikely]] {
      return std::unexpected(vmo.error());
    }

    const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
    if (!mapped) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(mapped.error());
    }

    auto* layout = new (*mapped) RingLayout{};
    const auto client_bell = sys::cap::create_notification();
    if (!client_bell) [[unlikely]] {
      (void)sys::mem::unmap(layout);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(client_bell.error());
    }

    const auto opened = FsClient{fs_ep}.open_ring(*vmo, ring_bytes, *client_bell);
    if (!opened) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *client_bell);
      (void)sys::mem::unmap(layout);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(opened.error());
    }

    return RingSession{fs_ep, opened->ring_id, *vmo, layout, *client_bell, opened->server_bell};
  }

  [[nodiscard]] sys::Result<bool> submit(const FsSqe& sqe, bool ring = true) noexcept {
    return m_ring.submit(sqe, ring);
  }

  void flush() noexcept { m_ring.flush(); }

  [[nodiscard]] sys::Result<bool> try_complete(FsCqe& out) noexcept {
    return m_ring.try_next_response(out);
  }

  [[nodiscard]] sys::Result<FsCqe> wait_complete() noexcept {
    FsCqe cqe{};
    const auto res = m_ring.next_response(cqe);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    return cqe;
  }

  [[nodiscard]] sys::Result<FsCqe> submit_sync(const FsSqe& sqe) noexcept {
    const auto pushed = submit(sqe, true);
    if (!pushed) [[unlikely]] {
      return std::unexpected(pushed.error());
    }

    if (!*pushed) [[unlikely]] {
      return std::unexpected(sys::Error::WouldBlock);
    }

    return wait_complete();
  }
};

// RAII client-side file/directory handle. Keeps sequential cursor locally (0-IPC seek).
class File {
  sys::CapId m_fs_ep{sys::NULL_CAP};
  std::uint32_t m_handle_id{0};
  std::uint64_t m_offset{0};
  bool m_owns_ep{false};

 public:
  constexpr File() noexcept = default;
  constexpr File(sys::CapId fs_ep, std::uint32_t handle_id, bool owns_ep) noexcept
      : m_fs_ep(fs_ep), m_handle_id(handle_id), m_owns_ep(owns_ep) {}

  File(const File&) = delete;
  File& operator=(const File&) = delete;

  File(File&& other) noexcept
      : m_fs_ep(std::exchange(other.m_fs_ep, sys::NULL_CAP)),
        m_handle_id(std::exchange(other.m_handle_id, 0)),
        m_offset(std::exchange(other.m_offset, 0)),
        m_owns_ep(std::exchange(other.m_owns_ep, false)) {}

  File& operator=(File&& other) noexcept {
    if (this != &other) {
      close();
      m_fs_ep = std::exchange(other.m_fs_ep, sys::NULL_CAP);
      m_handle_id = std::exchange(other.m_handle_id, 0);
      m_offset = std::exchange(other.m_offset, 0);
      m_owns_ep = std::exchange(other.m_owns_ep, false);
    }

    return *this;
  }

  ~File() noexcept { close(); }

  void close() noexcept {
    if (!m_fs_ep.is_null() && m_handle_id != 0) {
      (void)FsClient{m_fs_ep}.close(m_handle_id);
      m_handle_id = 0;
    }

    if (m_owns_ep && !m_fs_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_fs_ep);
    }

    m_fs_ep = sys::NULL_CAP;
    m_offset = 0;
    m_owns_ep = false;
  }

  [[nodiscard]] constexpr bool valid() const noexcept {
    return !m_fs_ep.is_null() && m_handle_id != 0;
  }

  [[nodiscard]] constexpr std::uint32_t handle_id() const noexcept { return m_handle_id; }
  [[nodiscard]] constexpr std::uint64_t offset() const noexcept { return m_offset; }
  void seek(std::uint64_t new_offset) noexcept { m_offset = new_offset; }
  [[nodiscard]] constexpr FsClient fs() const noexcept { return FsClient{m_fs_ep}; }

  [[nodiscard]] sys::Result<Stat> stat() const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().stat_handle(m_handle_id);
  }

  // Stateless pread/pwrite (do not mutate m_offset).
  [[nodiscard]] sys::Result<std::size_t> read_at(std::uint64_t off,
                                                 std::span<std::byte> out) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    std::size_t total = 0;
    while (total < out.size()) {
      const auto n = fs().read_inline(m_handle_id, off, out.subspan(total));
      if (!n) [[unlikely]] {
        return total > 0 ? sys::Result<std::size_t>{total} : std::unexpected(n.error());
      }

      if (*n == 0) {
        break;
      }

      total += *n;
      const auto next_off = ulib::maths::checked_add(off, static_cast<std::uint64_t>(*n));
      if (!next_off) [[unlikely]] {
        return total > 0 ? sys::Result<std::size_t>{total}
                         : std::unexpected(sys::Error::OutOfBounds);
      }

      off = *next_off;
    }

    return total;
  }

  [[nodiscard]] sys::Result<std::size_t> write_at(std::uint64_t off, std::span<const std::byte> in,
                                                  IoFlags flags = IoFlags::None) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    std::size_t total = 0;
    while (total < in.size()) {
      const auto n = fs().write_inline(m_handle_id, off, in.subspan(total), flags);
      if (!n) [[unlikely]] {
        return total > 0 ? sys::Result<std::size_t>{total} : std::unexpected(n.error());
      }

      if (*n == 0) {
        break;
      }

      total += *n;
      const auto next_off = ulib::maths::checked_add(off, static_cast<std::uint64_t>(*n));
      if (!next_off) [[unlikely]] {
        return total > 0 ? sys::Result<std::size_t>{total}
                         : std::unexpected(sys::Error::OutOfBounds);
      }

      off = *next_off;
    }

    return total;
  }

  [[nodiscard]] sys::Result<std::uint64_t> read_vmo(std::uint32_t buf_id, std::uint64_t file_offset,
                                                    std::uint64_t buf_offset,
                                                    std::uint64_t len) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().read_vmo(m_handle_id, buf_id, file_offset, buf_offset, len);
  }

  [[nodiscard]] sys::Result<std::uint64_t> write_vmo(std::uint32_t buf_id,
                                                     std::uint64_t file_offset,
                                                     std::uint64_t buf_offset, std::uint64_t len,
                                                     IoFlags flags = IoFlags::None) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().write_vmo(m_handle_id, buf_id, file_offset, buf_offset, len, flags);
  }

  // Sequential read/write advancing the client-local cursor.
  [[nodiscard]] sys::Result<std::size_t> read(std::span<std::byte> out) noexcept {
    const auto n = read_at(m_offset, out);
    if (n) {
      m_offset += *n;
    }

    return n;
  }

  [[nodiscard]] sys::Result<std::size_t> write(std::span<const std::byte> in,
                                               IoFlags flags = IoFlags::None) noexcept {
    const auto n = write_at(m_offset, in, flags);
    if (n) {
      m_offset += *n;
    }

    return n;
  }

  // Directory-capability-relative open (rights strictly attenuated by server).
  // Chases Reparse hops and retains independent endpoint ownership if parent owns its endpoint.
  [[nodiscard]] sys::Result<File> open_at(
      std::string_view rel_path, Rights rights = Rights::Read | Rights::Stat,
      OpenDisposition disposition = OpenDisposition::OpenExisting, ShareMode share = ShareMode::All,
      std::uint32_t mode = 0644) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    std::array<char, MAX_PATH> rel_buf{};
    std::string_view cur_path = rel_path;
    std::uint32_t cur_dir = m_handle_id;
    sys::CapId cur_ep = m_fs_ep;
    bool cur_owns_ep = false;
    Rights cur_limit = Rights::All;

    for (std::size_t hop = 0; hop < MAX_REPARSE_HOPS; ++hop) {
      if (!is_subset(rights, cur_limit)) [[unlikely]] {
        if (cur_owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        return std::unexpected(sys::Error::AccessDenied);
      }

      const auto out = FsClient{cur_ep}.open(cur_path, rights, disposition, share, cur_dir, mode);
      if (!out) [[unlikely]] {
        if (cur_owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        return std::unexpected(out.error());
      }

      if (out->status == OpenStatus::Opened) {
        if (!cur_owns_ep && m_owns_ep) {
          const auto dup = sys::cap::copy(sys::NULL_CAP, cur_ep, sys::NULL_CAP);
          if (!dup) [[unlikely]] {
            (void)FsClient{cur_ep}.close(out->handle_id);
            return std::unexpected(dup.error());
          }

          return File{*dup, out->handle_id, /*owns_ep=*/true};
        }

        return File{cur_ep, out->handle_id, cur_owns_ep};
      }

      if (out->status == OpenStatus::Reparse) {
        if (cur_owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        cur_ep = out->cap;
        cur_owns_ep = true;
        cur_dir = 0;
        cur_limit = attenuate_by_mount(cur_limit, out->reparse_flags);
        const std::string_view next = out->reparse_view();
        ulib::memcpy(rel_buf.data(), next.data(), next.size());
        cur_path = std::string_view{rel_buf.data(), next.size()};
        continue;
      }

      if (!out->cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, out->cap);
      }

      if (cur_owns_ep) {
        (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
      }

      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (cur_owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
    }

    return std::unexpected(sys::Error::InvalidState);
  }

  [[nodiscard]] sys::Result<void> truncate(std::uint64_t new_size) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().truncate(m_handle_id, new_size);
  }

  [[nodiscard]] sys::Result<ReadDirReply> readdir(std::uint64_t cursor) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().readdir(m_handle_id, cursor);
  }

  [[nodiscard]] sys::Result<BackingVmo> get_backing_vmo(
      Rights rights = Rights::Read) const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().get_backing_vmo(m_handle_id, rights);
  }

  [[nodiscard]] sys::Result<void> sync() const noexcept {
    if (!valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return fs().sync(m_handle_id);
  }
};

// Control-plane client for the "vfs" service.
class VfsClient {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr VfsClient() noexcept = default;
  explicit constexpr VfsClient(sys::CapId endpoint) noexcept : m_ep(endpoint) {}

  [[nodiscard]] static sys::Result<VfsClient> connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    if (const auto* si = startup_info(); si != nullptr) {
      if (const sys::CapId cap = si->find_cap(MGR_SERVICE_NAME); !cap.is_null()) {
        return VfsClient{cap};
      }
    }

    return registry::wait_for(MGR_SERVICE_NAME, registry_ep).transform([](sys::CapId ep) {
      return VfsClient{ep};
    });
  }

  [[nodiscard]] static sys::Result<VfsClient> try_connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    if (const auto* si = startup_info(); si != nullptr) {
      if (const sys::CapId cap = si->find_cap(MGR_SERVICE_NAME); !cap.is_null()) {
        return VfsClient{cap};
      }
    }

    return registry::lookup(MGR_SERVICE_NAME, registry_ep).transform([](sys::CapId ep) {
      return VfsClient{ep};
    });
  }

  [[nodiscard]] constexpr sys::CapId endpoint() const noexcept { return m_ep; }
  [[nodiscard]] constexpr bool valid() const noexcept { return !m_ep.is_null(); }

  [[nodiscard]] sys::Result<std::uint32_t> mount(
      std::string_view mount_point, sys::CapId fs_endpoint,
      MountFlags flags = MountFlags::None) const noexcept {
    if (mount_point.empty() || mount_point.size() > MAX_PATH || fs_endpoint.is_null())
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    MountReq req{
        .flags = flags,
        .path_len = static_cast<std::uint16_t>(mount_point.size()),
    };
    ulib::memcpy(req.path.data(), mount_point.data(), mount_point.size());

    // Grant Mint so VfsService can mint per-client badged FS endpoints on ResolveMount.
    const std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{
            .src_cap = fs_endpoint,
            .rights_mask =
                sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint,
        },
    };

    const auto reply = rpc::call<MountReply>(m_ep, std::to_underlying(VfsOp::Mount), req, caps);
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    return reply->mount_id;
  }

  [[nodiscard]] sys::Result<void> unmount(std::uint32_t mount_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(VfsOp::Unmount),
                          UnmountReq{.mount_id = mount_id});
  }

  [[nodiscard]] sys::Result<ResolvedMount> resolve_mount(std::string_view abs_path) const noexcept {
    const auto req = PathAtReq::from(0, abs_path);
    if (!req) [[unlikely]] {
      return std::unexpected(req.error());
    }

    auto reader = rpc::call_raw(m_ep, std::to_underlying(VfsOp::ResolveMount), *req);
    if (!reader) [[unlikely]] {
      return std::unexpected(reader.error());
    }

    const auto body = reader->read<ResolveMountReply>();
    const sys::CapId fs_ep = reader->cap(0);
    if (!body || fs_ep.is_null() || !body->checked_rel_path()) [[unlikely]] {
      reader->release_caps(0);
      return std::unexpected(sys::Error::InvalidState);
    }

    reader->release_caps(1);
    return ResolvedMount{
        .fs_endpoint = fs_ep,
        .mount_id = body->mount_id,
        .flags = body->flags,
        .rel_path_len = body->rel_path_len,
        .rel_path = body->rel_path,
    };
  }

  [[nodiscard]] sys::Result<std::uint32_t> publish_device(
      std::string_view dev_rel_path, sys::CapId dev_endpoint, NodeKind kind = NodeKind::Service,
      std::uint64_t size = 0, std::uint32_t block_size = sys::PAGE_SIZE,
      std::uint32_t mode = 0660) const noexcept {
    if (dev_rel_path.empty() || dev_rel_path.size() > MAX_PATH || dev_endpoint.is_null())
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    PublishDeviceReq req{
        .kind = kind,
        .mode = mode,
        .size = size,
        .block_size = block_size,
        .path_len = static_cast<std::uint16_t>(dev_rel_path.size()),
    };
    ulib::memcpy(req.path.data(), dev_rel_path.data(), dev_rel_path.size());

    const std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{
            .src_cap = dev_endpoint,
            .rights_mask = sys::CapRights::ClientCall | sys::CapRights::Grant,
        },
    };

    const auto reply =
        rpc::call<PublishDeviceReply>(m_ep, std::to_underlying(VfsOp::PublishDevice), req, caps);
    if (!reply) [[unlikely]] {
      return std::unexpected(reply.error());
    }

    return reply->dev_id;
  }

  [[nodiscard]] sys::Result<void> unpublish_device(std::uint32_t dev_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(VfsOp::UnpublishDevice),
                          UnpublishDeviceReq{.dev_id = dev_id});
  }
};

// Per-process capability namespace (Fuchsia/Plan 9 model).
// Maps canonical path prefixes ("/", "/dev", "/tmp", "/svc") directly to FS endpoints with local
// rights caps, and chases NT-style Reparse responses directly without proxying through vfs.
class Namespace {
  struct Entry {
    std::array<char, MAX_PATH> prefix{};
    std::uint16_t prefix_len{0};
    sys::CapId fs_ep{sys::NULL_CAP};
    Rights max_rights{Rights::All};
    bool owns_ep{false};
    bool active{false};

    [[nodiscard]] std::string_view prefix_view() const noexcept {
      return {prefix.data(), prefix_len};
    }

    void reset() noexcept {
      if (active && owns_ep && !fs_ep.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, fs_ep);
      }

      prefix_len = 0;
      fs_ep = sys::NULL_CAP;
      max_rights = Rights::All;
      owns_ep = false;
      active = false;
    }
  };

  std::array<Entry, MAX_NAMESPACE_ENTRIES> m_entries{};

  [[nodiscard]] const Entry* match_longest(std::string_view canon_path) const noexcept {
    const Entry* best = nullptr;
    for (const auto& e : m_entries) {
      if (!e.active) {
        continue;
      }

      const std::string_view p = e.prefix_view();
      if (prefix_matches(canon_path, p) && (best == nullptr || p.size() > best->prefix_len)) {
        best = &e;
      }
    }

    return best;
  }

  struct RawOpenResult {
    OpenStatus status{OpenStatus::Opened};
    sys::CapId ep{sys::NULL_CAP};
    bool owns_ep{false};
    std::uint32_t handle_id{0};
    sys::CapId service_cap{sys::NULL_CAP};
  };

  [[nodiscard]] sys::Result<RawOpenResult> resolve_open(std::string_view abs_path, Rights rights,
                                                        OpenDisposition disposition,
                                                        ShareMode share,
                                                        std::uint32_t mode) const noexcept {
    std::array<char, MAX_PATH> canon_buf{};
    const auto canon_len = canonicalize_path(abs_path, canon_buf);
    if (!canon_len) [[unlikely]] {
      return std::unexpected(canon_len.error());
    }

    const std::string_view canon{canon_buf.data(), *canon_len};

    const Entry* entry = match_longest(canon);
    if (entry == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    if (!is_subset(rights, entry->max_rights)) [[unlikely]] {
      return std::unexpected(sys::Error::AccessDenied);
    }

    std::array<char, MAX_PATH> rel_buf{};
    std::string_view rel = strip_prefix(canon, entry->prefix_view());
    sys::CapId cur_ep = entry->fs_ep;
    bool owns_ep = false;
    Rights cur_limit = entry->max_rights;

    for (std::size_t hop = 0; hop < MAX_REPARSE_HOPS; ++hop) {
      if (!is_subset(rights, cur_limit)) [[unlikely]] {
        if (owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        return std::unexpected(sys::Error::AccessDenied);
      }

      const auto out = FsClient{cur_ep}.open(rel, rights, disposition, share, 0, mode);
      if (!out) [[unlikely]] {
        if (owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        return std::unexpected(out.error());
      }

      if (out->status == OpenStatus::Opened) {
        return RawOpenResult{
            .status = OpenStatus::Opened,
            .ep = cur_ep,
            .owns_ep = owns_ep,
            .handle_id = out->handle_id,
        };
      }

      if (out->status == OpenStatus::Service) {
        if (owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        return RawOpenResult{
            .status = OpenStatus::Service,
            .service_cap = out->cap,
        };
      }

      if (out->status == OpenStatus::Reparse) {
        if (owns_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
        }

        cur_ep = out->cap;
        owns_ep = true;
        cur_limit = attenuate_by_mount(cur_limit, out->reparse_flags);
        const std::string_view next = out->reparse_view();
        ulib::memcpy(rel_buf.data(), next.data(), next.size());
        rel = std::string_view{rel_buf.data(), next.size()};
        continue;
      }

      if (!out->cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, out->cap);
      }

      if (owns_ep) {
        (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
      }

      return std::unexpected(sys::Error::InvalidState);
    }

    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, cur_ep);
    }

    return std::unexpected(sys::Error::InvalidState);
  }

 public:
  constexpr Namespace() noexcept = default;
  Namespace(const Namespace&) = delete;
  Namespace& operator=(const Namespace&) = delete;

  Namespace(Namespace&& other) noexcept : m_entries(other.m_entries) {
    for (auto& e : other.m_entries) {
      e.fs_ep = sys::NULL_CAP;
      e.owns_ep = false;
      e.active = false;
      e.prefix_len = 0;
    }
  }

  Namespace& operator=(Namespace&& other) noexcept {
    if (this != &other) {
      clear();
      m_entries = other.m_entries;
      for (auto& e : other.m_entries) {
        e.fs_ep = sys::NULL_CAP;
        e.owns_ep = false;
        e.active = false;
        e.prefix_len = 0;
      }
    }

    return *this;
  }

  ~Namespace() noexcept { clear(); }

  void clear() noexcept {
    for (auto& e : m_entries) {
      e.reset();
    }
  }

  [[nodiscard]] sys::Result<void> bind(std::string_view prefix, sys::CapId fs_ep,
                                       Rights max_rights = Rights::All,
                                       bool take_ownership = false) noexcept {
    if (fs_ep.is_null()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    std::array<char, MAX_PATH> canon_buf{};
    const auto canon_len = canonicalize_path(prefix, canon_buf);
    if (!canon_len) [[unlikely]] {
      return std::unexpected(canon_len.error());
    }

    const std::string_view canon{canon_buf.data(), *canon_len};
    Entry* free_slot = nullptr;
    for (auto& e : m_entries) {
      if (e.active && e.prefix_view() == canon) {
        if (e.owns_ep && !e.fs_ep.is_null() && e.fs_ep != fs_ep) {
          (void)sys::cap::remove(sys::NULL_CAP, e.fs_ep);
        }

        e.fs_ep = fs_ep;
        e.max_rights = max_rights;
        e.owns_ep = take_ownership;
        return {};
      }

      if (!e.active && free_slot == nullptr) {
        free_slot = &e;
      }
    }

    if (free_slot == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::QuotaExceeded);
    }

    free_slot->prefix_len = static_cast<std::uint16_t>(canon.size());
    ulib::memcpy(free_slot->prefix.data(), canon.data(), canon.size());
    free_slot->fs_ep = fs_ep;
    free_slot->max_rights = max_rights;
    free_slot->owns_ep = take_ownership;
    free_slot->active = true;
    return {};
  }

  [[nodiscard]] sys::Result<void> unbind(std::string_view prefix) noexcept {
    std::array<char, MAX_PATH> canon_buf{};
    const auto canon_len = canonicalize_path(prefix, canon_buf);
    if (!canon_len) [[unlikely]] {
      return std::unexpected(canon_len.error());
    }

    const std::string_view canon{canon_buf.data(), *canon_len};
    for (auto& e : m_entries) {
      if (e.active && e.prefix_view() == canon) {
        e.reset();
        return {};
      }
    }

    return std::unexpected(sys::Error::NotFound);
  }

  [[nodiscard]] sys::Result<void> resolve_and_bind(VfsClient vfs, std::string_view prefix,
                                                   Rights max_rights = Rights::All) noexcept {
    if (!vfs.valid()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    std::array<char, MAX_PATH> canon_buf{};
    const auto canon_len = canonicalize_path(prefix, canon_buf);
    if (!canon_len) [[unlikely]] {
      return std::unexpected(canon_len.error());
    }

    const std::string_view canon{canon_buf.data(), *canon_len};

    const auto resolved = vfs.resolve_mount(canon);
    if (!resolved) [[unlikely]] {
      return std::unexpected(resolved.error());
    }

    // Bind only when the resolved mount matches the requested prefix directly (rel_path == "/"),
    // or fall back to binding the resolved root endpoint at the canonical prefix.
    const Rights eff = attenuate_by_mount(max_rights, resolved->flags);
    const auto bound = bind(canon, resolved->fs_endpoint, eff, /*take_ownership=*/true);
    if (!bound) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, resolved->fs_endpoint);
      return bound;
    }

    return {};
  }

  // Opens an absolute path, automatically chasing up to MAX_REPARSE_HOPS mount crossings.
  [[nodiscard]] sys::Result<File> open(std::string_view abs_path,
                                       Rights rights = Rights::Read | Rights::Stat,
                                       OpenDisposition disposition = OpenDisposition::OpenExisting,
                                       ShareMode share = ShareMode::All,
                                       std::uint32_t mode = 0644) const noexcept {
    const auto res = resolve_open(abs_path, rights, disposition, share, mode);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    if (res->status == OpenStatus::Opened) {
      return File{res->ep, res->handle_id, res->owns_ep};
    }

    if (!res->service_cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, res->service_cap);
    }

    return std::unexpected(sys::Error::InvalidArgument);
  }

  // Opens a typed Service node (e.g. "/dev/fb0"), chasing up to MAX_REPARSE_HOPS crossings.
  [[nodiscard]] sys::Result<sys::CapId> open_service(std::string_view abs_path) const noexcept {
    const auto res = resolve_open(abs_path, Rights::Traverse | Rights::Stat,
                                  OpenDisposition::OpenExisting, ShareMode::All, 0);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    if (res->status == OpenStatus::Service) {
      return res->service_cap;
    }

    if (res->status == OpenStatus::Opened) {
      (void)FsClient{res->ep}.close(res->handle_id);
      if (res->owns_ep && !res->ep.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, res->ep);
      }
    }

    return std::unexpected(sys::Error::InvalidArgument);
  }
};
}  // namespace user::rt::vfs

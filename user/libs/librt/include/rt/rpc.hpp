#pragma once

#include <string.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <maths.hpp>
#include <span>
#include <type_traits>
#include <utility>

#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::rpc {
inline constexpr std::size_t MAX_PAYLOAD_BYTES =
    sys::MsgTag::MAX_TOTAL_WORDS * sizeof(std::uint64_t);

template <typename T>
concept Payload = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
                  sizeof(T) <= MAX_PAYLOAD_BYTES;

namespace detail {
[[nodiscard]] constexpr std::uint8_t words_for_bytes(const std::size_t bytes) noexcept {
  return static_cast<std::uint8_t>(ulib::maths::div_round_up(bytes, sizeof(std::uint64_t)));
}

[[nodiscard]] inline sys::Result<sys::IpcBuffer*> ensure_buffer() noexcept {
  if (sys::IpcBuffer* const buf = sys::ipc::default_buffer(); buf != nullptr) [[likely]] {
    return buf;
  }

  return sys::ipc::init_default_buffer();
}

// Packs raw bytes into `msg.words` and (if > 6 words) into `overflow_out`.
inline std::uint8_t pack_bytes(std::span<const std::byte> data, sys::Message& msg,
                               std::span<std::uint64_t> overflow_out) noexcept {
  const std::uint8_t total_words = words_for_bytes(data.size());
  if (total_words == 0) {
    return 0;
  }

  constexpr std::size_t INLINE_BYTES = sys::MsgTag::MAX_INLINE_WORDS * sizeof(std::uint64_t);
  const std::size_t inline_bytes = std::min(data.size(), INLINE_BYTES);
  if ((inline_bytes % sizeof(std::uint64_t)) != 0) {
    msg.words[inline_bytes / sizeof(std::uint64_t)] = 0;
  }

  ulib::memcpy(msg.words.data(), data.data(), inline_bytes);

  if (data.size() > inline_bytes) {
    const std::size_t extra_bytes = data.size() - inline_bytes;
    if ((extra_bytes % sizeof(std::uint64_t)) != 0) {
      overflow_out[extra_bytes / sizeof(std::uint64_t)] = 0;
    }

    ulib::memcpy(overflow_out.data(), data.data() + inline_bytes, extra_bytes);
  }

  return total_words;
}

[[nodiscard]] inline sys::Result<sys::Message> stage_for_send(
    std::uint32_t label, std::span<const std::byte> data, std::span<const sys::CapTransfer> caps,
    sys::Error status = sys::Error::Success) noexcept {
  if (data.size() > MAX_PAYLOAD_BYTES || caps.size() > sys::MsgTag::MAX_EXTRA_CAPS) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const std::uint8_t total_words = words_for_bytes(data.size());
  sys::Message msg{};
  std::span<std::uint64_t> overflow{};

  if (total_words > sys::MsgTag::MAX_INLINE_WORDS || !caps.empty()) {
    auto buf = ensure_buffer();
    if (!buf) [[unlikely]] {
      return std::unexpected(buf.error());
    }

    overflow = (*buf)->overflow_words;
    std::ranges::copy(caps, (*buf)->send_caps.begin());
  }

  (void)pack_bytes(data, msg, overflow);
  msg.tag = sys::MsgTag::make(label, total_words, static_cast<std::uint8_t>(caps.size()),
                              sys::MsgFlags::None, status);
  return msg;
}
}  // namespace detail

// Read-only view of a received Message (either a server request or a client reply).
class Reader {
  sys::Message m_msg{};
  const sys::IpcBuffer* m_buf{nullptr};

 public:
  Reader() noexcept = default;
  Reader(const sys::Message& msg, const sys::IpcBuffer* const buf) noexcept
      : m_msg(msg), m_buf(buf) {}

  [[nodiscard]] std::uint32_t label() const noexcept { return m_msg.tag.get_label(); }
  [[nodiscard]] std::uint64_t badge() const noexcept { return m_msg.badge; }
  [[nodiscard]] std::uint8_t word_count() const noexcept { return m_msg.tag.get_length(); }
  [[nodiscard]] sys::Error status() const noexcept { return m_msg.tag.error(); }
  [[nodiscard]] bool reply_required() const noexcept {
    return (std::to_underlying(m_msg.tag.get_flags()) &
            std::to_underlying(sys::MsgFlags::ReplyRequired)) != 0;
  }

  [[nodiscard]] std::uint64_t word(const std::size_t index) const noexcept {
    if (index >= word_count()) {
      return 0;
    }

    if (index < sys::MsgTag::MAX_INLINE_WORDS) {
      return m_msg.words[index];
    }

    if (m_buf != nullptr && index < sys::MsgTag::MAX_TOTAL_WORDS) {
      return m_buf->overflow_words[index - sys::MsgTag::MAX_INLINE_WORDS];
    }

    return 0;
  }

  [[nodiscard]] std::size_t cap_count() const noexcept {
    // Fast-path register-only receives leave IpcBuffer::received_cap_count stale, so the tag's
    // extra_caps field is authoritative when zero.
    const std::uint8_t tag_caps = m_msg.tag.get_extra_caps();
    if (tag_caps == 0 || m_buf == nullptr) {
      return 0;
    }

    return std::min<std::size_t>(
        {tag_caps, m_buf->received_cap_count, sys::MsgTag::MAX_EXTRA_CAPS});
  }

  [[nodiscard]] sys::CapId cap(const std::size_t index) const noexcept {
    return index < cap_count() ? m_buf->recv_caps[index] : sys::NULL_CAP;
  }

  [[nodiscard]] std::span<const sys::CapId> caps() const noexcept {
    return m_buf != nullptr ? std::span{m_buf->recv_caps.data(), cap_count()}
                            : std::span<const sys::CapId>{};
  }

  void release_caps(const std::size_t from_index = 0) const noexcept {
    const std::size_t count = cap_count();
    for (std::size_t i = from_index; i < count; ++i) {
      const sys::CapId c = cap(i);
      if (!c.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, c);
      }
    }
  }

  // Unpacks raw bytes starting at `byte_offset` directly from message/overflow words.
  [[nodiscard]] sys::Result<void> read_bytes(std::span<std::byte> out,
                                             std::size_t byte_offset = 0) const noexcept {
    if (out.empty()) {
      return {};
    }

    if (byte_offset > MAX_PAYLOAD_BYTES || out.size() > MAX_PAYLOAD_BYTES - byte_offset)
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const std::size_t total_bytes = byte_offset + out.size();
    if (word_count() < detail::words_for_bytes(total_bytes)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    constexpr std::size_t INLINE_BYTES = sys::MsgTag::MAX_INLINE_WORDS * sizeof(std::uint64_t);
    std::size_t copied = 0;

    if (byte_offset < INLINE_BYTES) {
      const std::size_t chunk = std::min(out.size(), INLINE_BYTES - byte_offset);
      ulib::memcpy(out.data(), reinterpret_cast<const std::byte*>(m_msg.words.data()) + byte_offset,
                   chunk);
      copied = chunk;
    }

    if (copied < out.size()) {
      if (m_buf == nullptr) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidState);
      }

      const std::size_t ov_off = byte_offset + copied - INLINE_BYTES;
      ulib::memcpy(out.data() + copied,
                   reinterpret_cast<const std::byte*>(m_buf->overflow_words.data()) + ov_off,
                   out.size() - copied);
    }

    return {};
  }

  // Unpacks a trivially-copyable Payload struct from the message words.
  template <Payload T>
  [[nodiscard]] sys::Result<T> read() const noexcept {
    const std::uint8_t needed = detail::words_for_bytes(sizeof(T));
    if (word_count() < needed) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (needed > sys::MsgTag::MAX_INLINE_WORDS && m_buf == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    T value{};
    constexpr std::size_t INLINE_BYTES = sys::MsgTag::MAX_INLINE_WORDS * sizeof(std::uint64_t);
    const std::size_t inline_bytes = std::min(sizeof(T), INLINE_BYTES);
    ulib::memcpy(&value, m_msg.words.data(), inline_bytes);

    if (sizeof(T) > inline_bytes) {
      ulib::memcpy(reinterpret_cast<std::byte*>(&value) + inline_bytes,
                   m_buf->overflow_words.data(), sizeof(T) - inline_bytes);
    }

    return value;
  }
};

using Request = Reader;

// Response returned by a server request handler. Holds overflow data locally until the server
// loop stages it into the thread's IpcBuffer right before calling reply_recv() / reply().
// Move-only so unsent move-transfer capabilities (`move = 1`) are reclaimed if a Reply is dropped
// without sending (e.g., on one-way sends or staging/transport failures).
class Reply {
 public:
  enum class Kind : std::uint8_t { Send, Defer, None };

  Reply(const Reply&) = delete;
  Reply& operator=(const Reply&) = delete;

  Reply(Reply&& other) noexcept
      : m_kind(other.m_kind),
        m_msg(other.m_msg),
        m_overflow(other.m_overflow),
        m_caps(other.m_caps),
        m_cap_count(other.m_cap_count) {
    other.m_kind = Kind::None;
    other.m_cap_count = 0;
  }

  Reply& operator=(Reply&& other) noexcept {
    if (this != &other) {
      release_moved_caps();
      m_kind = other.m_kind;
      m_msg = other.m_msg;
      m_overflow = other.m_overflow;
      m_caps = other.m_caps;
      m_cap_count = other.m_cap_count;
      other.m_kind = Kind::None;
      other.m_cap_count = 0;
    }
    return *this;
  }

  ~Reply() noexcept { release_moved_caps(); }

  void disarm_moved_caps() noexcept { m_cap_count = 0; }

  void release_moved_caps() noexcept {
    for (std::uint8_t i = 0; i < m_cap_count; ++i) {
      if (m_caps[i].move != 0 && !m_caps[i].src_cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, m_caps[i].src_cap);
      }
    }
    m_cap_count = 0;
  }

  [[nodiscard]] static Reply ok() noexcept {
    Reply r{};
    r.m_kind = Kind::Send;
    r.m_msg.tag = sys::MsgTag::make(0, 0, 0, sys::MsgFlags::None, sys::Error::Success);
    return r;
  }

  template <Payload T>
  [[nodiscard]] static Reply ok(const T& payload,
                                const std::span<const sys::CapTransfer> caps = {}) noexcept {
    if (caps.size() > sys::MsgTag::MAX_EXTRA_CAPS) [[unlikely]] {
      return error(sys::Error::InvalidArgument);
    }

    Reply r{};
    r.m_kind = Kind::Send;
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(&payload), sizeof(T)};
    const std::uint8_t words = detail::pack_bytes(bytes, r.m_msg, r.m_overflow);
    r.m_cap_count = static_cast<std::uint8_t>(caps.size());
    std::copy_n(caps.begin(), r.m_cap_count, r.m_caps.begin());
    r.m_msg.tag =
        sys::MsgTag::make(0, words, r.m_cap_count, sys::MsgFlags::None, sys::Error::Success);
    return r;
  }

  [[nodiscard]] static Reply ok_cap(const sys::CapId cap,
                                    const sys::CapRights mask = sys::CapRights::All,
                                    const std::uint64_t badge = 0) noexcept {
    Reply r{};
    r.m_kind = Kind::Send;
    r.m_caps[0] = sys::CapTransfer{.src_cap = cap, .rights_mask = mask, .new_badge = badge};
    r.m_cap_count = 1;
    r.m_msg.tag = sys::MsgTag::make(0, 0, 1, sys::MsgFlags::None, sys::Error::Success);
    return r;
  }

  [[nodiscard]] static Reply ok_move_cap(const sys::CapId cap,
                                         const sys::CapRights mask = sys::CapRights::All,
                                         const std::uint64_t badge = 0) noexcept {
    Reply r{};
    r.m_kind = Kind::Send;
    r.m_caps[0] =
        sys::CapTransfer{.src_cap = cap, .rights_mask = mask, .move = 1, .new_badge = badge};
    r.m_cap_count = 1;
    r.m_msg.tag = sys::MsgTag::make(0, 0, 1, sys::MsgFlags::None, sys::Error::Success);
    return r;
  }

  [[nodiscard]] static Reply error(const sys::Error err) noexcept {
    Reply r{};
    r.m_kind = Kind::Send;
    r.m_msg.tag = sys::MsgTag::make(0, 0, 0, sys::MsgFlags::None, err);
    return r;
  }

  // Handler saved the reply cap (via sys::ipc::save_reply()) and will reply later.
  [[nodiscard]] static Reply defer() noexcept {
    Reply r{};
    r.m_kind = Kind::Defer;
    return r;
  }

  // No reply to send (e.g. one-way send).
  [[nodiscard]] static Reply none() noexcept {
    Reply r{};
    r.m_kind = Kind::None;
    return r;
  }

  [[nodiscard]] Kind kind() const noexcept { return m_kind; }

  // Stages any overflow words / send_caps into the current thread's IpcBuffer.
  [[nodiscard]] sys::Result<sys::Message> stage() const noexcept {
    const std::uint8_t words = m_msg.tag.get_length();
    if (words > sys::MsgTag::MAX_INLINE_WORDS || m_cap_count > 0) {
      const auto buf = detail::ensure_buffer();
      if (!buf) [[unlikely]] {
        return std::unexpected(buf.error());
      }

      if (words > sys::MsgTag::MAX_INLINE_WORDS) {
        const std::size_t extra = words - sys::MsgTag::MAX_INLINE_WORDS;
        std::copy_n(m_overflow.begin(), extra, (*buf)->overflow_words.begin());
      }

      if (m_cap_count > 0) {
        std::copy_n(m_caps.begin(), m_cap_count, (*buf)->send_caps.begin());
      }
    }

    return m_msg;
  }

 private:
  Reply() noexcept = default;
  Kind m_kind{Kind::None};
  sys::Message m_msg{};
  std::array<std::uint64_t, sys::MsgTag::MAX_OVERFLOW_WORDS> m_overflow{};
  std::array<sys::CapTransfer, sys::MsgTag::MAX_EXTRA_CAPS> m_caps{};
  std::uint8_t m_cap_count{0};
};

// Client RPC helpers

// Raw call returning a Reader (use when the reply carries capabilities alongside data).
[[nodiscard]] inline sys::Result<Reader> call_bytes(
    sys::CapId endpoint, std::uint32_t label, std::span<const std::byte> req_bytes,
    std::span<const sys::CapTransfer> caps = {}) noexcept {
  auto msg = detail::stage_for_send(label, req_bytes, caps);
  if (!msg) [[unlikely]] {
    return std::unexpected(msg.error());
  }

  auto reply = sys::ipc::call(endpoint, *msg);
  if (!reply) [[unlikely]] {
    return std::unexpected(reply.error());
  }

  if (reply->tag.has_error()) [[unlikely]] {
    Reader{*reply, sys::ipc::default_buffer()}.release_caps(0);
    const sys::Error err = reply->tag.error();
    return std::unexpected(err != sys::Error::Success ? err : sys::Error::InvalidState);
  }

  return Reader{*reply, sys::ipc::default_buffer()};
}

template <Payload Req>
[[nodiscard]] sys::Result<Reader> call_raw(sys::CapId endpoint, std::uint32_t label, const Req& req,
                                           std::span<const sys::CapTransfer> caps = {}) noexcept {
  std::span bytes{reinterpret_cast<const std::byte*>(&req), sizeof(Req)};
  return call_bytes(endpoint, label, bytes, caps);
}

template <Payload Resp, Payload Req>
[[nodiscard]] sys::Result<Resp> call(sys::CapId endpoint, std::uint32_t label, const Req& req,
                                     std::span<const sys::CapTransfer> caps = {}) noexcept {
  return call_raw(endpoint, label, req, caps).and_then([](const Reader& r) {
    auto val = r.read<Resp>();
    r.release_caps(0);
    return val;
  });
}

template <Payload Resp>
[[nodiscard]] sys::Result<Resp> call(sys::CapId endpoint, std::uint32_t label,
                                     std::span<const sys::CapTransfer> caps = {}) noexcept {
  return call_bytes(endpoint, label, {}, caps).and_then([](const Reader& r) {
    auto val = r.read<Resp>();
    r.release_caps(0);
    return val;
  });
}

template <Payload Req>
[[nodiscard]] sys::Result<void> call_void(sys::CapId endpoint, std::uint32_t label, const Req& req,
                                          std::span<const sys::CapTransfer> caps = {}) noexcept {
  return call_raw(endpoint, label, req, caps).transform([](const Reader& r) { r.release_caps(0); });
}

[[nodiscard]] inline sys::Result<void> call_void(
    sys::CapId endpoint, std::uint32_t label,
    std::span<const sys::CapTransfer> caps = {}) noexcept {
  return call_bytes(endpoint, label, {}, caps).transform([](const Reader& r) {
    r.release_caps(0);
  });
}

template <Payload Req>
[[nodiscard]] sys::Result<void> send(sys::CapId endpoint, std::uint32_t label, const Req& req,
                                     std::span<const sys::CapTransfer> caps = {}) noexcept {
  const std::span bytes{
      reinterpret_cast<const std::byte*>(&req),
      sizeof(Req),
  };

  auto msg = detail::stage_for_send(label, bytes, caps);
  if (!msg) [[unlikely]] {
    return std::unexpected(msg.error());
  }

  return sys::ipc::send(endpoint, *msg);
}

// Server Event Loop
class Server {
  sys::CapId m_endpoint;
  sys::CapId m_notification;
  sys::CapId m_fault_endpoint;
  std::uint64_t m_fault_badge;
  std::atomic<bool> m_running{false};

 public:
  explicit constexpr Server(sys::CapId endpoint, sys::CapId bound_notification = sys::NULL_CAP,
                            sys::CapId fault_endpoint = sys::NULL_CAP,
                            std::uint64_t fault_badge = 0) noexcept
      : m_endpoint(endpoint),
        m_notification(bound_notification),
        m_fault_endpoint(fault_endpoint),
        m_fault_badge(fault_badge) {}

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  Server(Server&&) = delete;
  Server& operator=(Server&&) = delete;

  void stop() noexcept { m_running.store(false, std::memory_order_release); }

  // Runs until stop() is called or the endpoint is closed/invalid.
  //   on_request(const Request&) -> Reply
  //   on_notify(std::uint64_t bits) -> void
  template <typename RequestHandler, typename NotifyHandler>
  [[nodiscard]] sys::Result<void> run(RequestHandler&& on_request,
                                      NotifyHandler&& on_notify) noexcept {
    if (!detail::ensure_buffer()) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (!m_notification.is_null()) {
      auto bound =
          sys::thread::configure(sys::SELF_CAP, m_notification, m_fault_endpoint, m_fault_badge);
      if (!bound) [[unlikely]] {
        return bound;
      }
    }

    m_running.store(true, std::memory_order_release);
    bool has_pending_reply = false;
    Reply pending_reply = Reply::none();

    sys::Result<void> exit_status{};
    while (m_running.load(std::memory_order_acquire)) {
      sys::Result<sys::Message> received = std::unexpected(sys::Error::InvalidState);

      if (has_pending_reply) {
        auto staged = pending_reply.stage();
        has_pending_reply = false;
        if (!staged) [[unlikely]] {
          exit_status = std::unexpected(staged.error());
          break;
        }

        received = sys::ipc::reply_recv(m_endpoint, *staged);
        if (received) {
          pending_reply.disarm_moved_caps();
        }
      } else {
        received = sys::ipc::recv(m_endpoint);
      }

      if (!received) [[unlikely]] {
        exit_status = std::unexpected(received.error());
        break;
      }

      if (received->tag.is_notification()) {
        on_notify(received->badge);
        continue;
      }

      const Request req{
          *received,
          sys::ipc::default_buffer(),
      };

      Reply reply = on_request(req);

      if (reply.kind() == Reply::Kind::Send && req.reply_required()) {
        pending_reply = std::move(reply);
        has_pending_reply = true;
      }
    }

    // Flush a final reply if stop() was called from inside on_request().
    if (has_pending_reply) {
      if (const auto staged = pending_reply.stage()) {
        if (sys::ipc::reply(*staged)) {
          pending_reply.disarm_moved_caps();
        }
      }
    }

    if (!m_notification.is_null()) {
      (void)sys::thread::configure(sys::SELF_CAP, sys::NULL_CAP, m_fault_endpoint, m_fault_badge);
    }

    return exit_status;
  }

  // Convenience overload for pure-RPC servers without a bound Notification.
  template <typename RequestHandler>
  [[nodiscard]] sys::Result<void> run(RequestHandler&& on_request) noexcept {
    return run(std::forward<RequestHandler>(on_request), [](std::uint64_t) noexcept {});
  }
};
}  // namespace user::rt::rpc
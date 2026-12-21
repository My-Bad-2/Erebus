module;

#include <cstddef>

module erebus.kernel;

import std;
import :base;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :priv_syscall_handlers;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::syscall::handlers {
namespace {
using ipc::IpcBuffer;
using ipc::MsgTag;

[[nodiscard]] std::size_t overflow_words(MsgTag tag) noexcept {
  std::size_t length = std::min(tag.get_length(), MsgTag::MAX_TOTAL_WORDS);
  return length > MsgTag::MAX_INLINE_WORDS ? length - MsgTag::MAX_INLINE_WORDS : 0;
}

[[nodiscard]] std::size_t extra_caps(MsgTag tag) noexcept {
  return std::min(tag.get_extra_caps(), MsgTag::MAX_EXTRA_CAPS);
}

[[nodiscard]] memory::VirtualAddress field(memory::VirtualAddress buffer,
                                           std::size_t offset) noexcept {
  return buffer + static_cast<memory::VirtualAddress::OffsetType>(offset);
}

// Copies a message's extra words and capability descriptors from the user's buffer to ours.
[[nodiscard]] std::expected<void, Error> stage(const ipc::ThreadIpcContext& ctx,
                                               MsgTag tag) noexcept {
  std::size_t words = overflow_words(tag);
  std::size_t caps = extra_caps(tag);
  if (words == 0 && caps == 0) [[likely]] {
    return {};
  }

  IpcBuffer* buffer = ctx.buffer();
  if (buffer == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  memory::VirtualAddress user = ctx.user_buffer();
  if (words != 0) {
    if (auto res =
            copy_from_user(field(user, offsetof(IpcBuffer, overflow_words)),
                           std::as_writable_bytes(std::span{buffer->overflow_words}.first(words)));
        !res) [[unlikely]] {
      return res;
    }
  }

  if (caps != 0) {
    return copy_from_user(field(user, offsetof(IpcBuffer, send_caps)),
                          std::as_writable_bytes(std::span{buffer->send_caps}.first(caps)));
  }

  return {};
}

// The other way, after a "receive". The message is the thread's by now, so a failed copy can't
// give it back: the tag says what happened. Capabilities are in the CSpace either way.
void publish(const ipc::ThreadIpcContext& ctx, ipc::Message& message) noexcept {
  std::size_t words = overflow_words(message.tag);
  std::size_t caps = extra_caps(message.tag);
  if (words == 0 && caps == 0 &&
      !ipc::has_msg_flag(message.tag.get_flags(), ipc::MsgFlags::KernelError)) [[likely]] {
    return;
  }

  const IpcBuffer* buffer = ctx.buffer();
  memory::VirtualAddress user = ctx.user_buffer();
  if (buffer == nullptr || user.is_null()) [[unlikely]] {
    return;
  }

  if (words == 0 && caps == 0) {
    (void)copy_to_user(field(user, offsetof(IpcBuffer, received_cap_count)), 0);
    return;
  }

  std::expected<void, Error> copied{};
  if (words != 0) {
    copied = copy_to_user(field(user, offsetof(IpcBuffer, overflow_words)),
                          std::as_bytes(std::span{buffer->overflow_words}.first(words)));
  }

  if (copied && caps != 0) {
    copied = copy_to_user(field(user, offsetof(IpcBuffer, recv_caps)),
                          std::as_bytes(std::span{buffer->recv_caps}.first(caps)))
                 .and_then([&] {
                   return copy_to_user(field(user, offsetof(IpcBuffer, received_cap_count)),
                                       buffer->received_cap_count);
                 });
  } else if (copied) {
    copied = copy_to_user(field(user, offsetof(IpcBuffer, received_cap_count)),
                          buffer->received_cap_count);
  }

  if (!copied) [[unlikely]] {
    if (caps != 0 && ctx.cspace() != nullptr) {
      for (std::size_t i = 0; i < caps; ++i) {
        if (!buffer->recv_caps[i].is_null()) {
          (void)ctx.cspace()->remove(buffer->recv_caps[i]);
        }
      }
    }

    message.tag.fail(copied.error());
  }
}

// What every message call starts with: the caller's context, and what it sends staged.
[[nodiscard]] std::expected<ipc::ThreadIpcContext*, Error> sender(MsgTag tag) noexcept {
  return caller_context().and_then(
      [tag](ipc::ThreadIpcContext* ctx) -> std::expected<ipc::ThreadIpcContext*, Error> {
        return stage(*ctx, tag).transform([ctx] { return ctx; });
      });
}

// Hands a received message back to user code. Returns what RAX gets for result.
std::int64_t deliver(const Frame& frame, const ipc::ThreadIpcContext& ctx, ipc::Message& message,
                     const std::expected<void, Error>& result) noexcept {
  if (!result) [[unlikely]] {
    return encode_error(result.error());
  }

  publish(ctx, message);
  frame.set_message(message);
  return 0;
}

using SendFn = std::expected<void, Error> (*)(ipc::ThreadIpcContext&, ipc::CapId,
                                              const ipc::Message&) noexcept;
using RecvFn = std::expected<void, Error> (*)(ipc::ThreadIpcContext&, ipc::CapId,
                                              ipc::Message&) noexcept;

std::int64_t send_with(const Frame& frame, SendFn send) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  ipc::Message message = frame.message();
  auto ctx = sender(message.tag);
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  return to_rax(send(**ctx, *id, message));
}

std::int64_t recv_with(const Frame& frame, RecvFn recv) noexcept {
  auto id = frame.cap_arg<0>();
  auto ctx = caller_context();
  if (Error err = first_error(id, ctx); err != Error::Success) [[unlikely]] {
    return encode_error(err);
  }

  ipc::Message message{};
  return deliver(frame, **ctx, message, recv(**ctx, *id, message));
}

using WaitFn = std::expected<std::uint64_t, Error> (*)(const ipc::ThreadIpcContext&,
                                                       ipc::CapId) noexcept;

std::int64_t wait_with(const Frame& frame, WaitFn wait) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  auto bits =
      caller_context().and_then([&](const ipc::ThreadIpcContext* ctx) { return wait(*ctx, *id); });
  if (!bits) [[unlikely]] {
    return encode_error(bits.error());
  }

  frame.set_second_result(*bits);
  return 0;
}
}  // namespace

std::int64_t ipc_call(const Frame& frame) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  ipc::Message request = frame.message();
  auto ctx = sender(request.tag);
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  ipc::Message reply{};
  return deliver(frame, **ctx, reply, ipc::call(**ctx, *id, request, reply));
}

std::int64_t ipc_reply_recv(const Frame& frame) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  ipc::Message reply = frame.message();
  auto ctx = sender(reply.tag);
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  ipc::Message next{};
  return deliver(frame, **ctx, next, ipc::reply_recv(**ctx, *id, reply, next));
}

std::int64_t ipc_send(const Frame& frame) noexcept { return send_with(frame, &ipc::send); }
std::int64_t ipc_try_send(const Frame& frame) noexcept { return send_with(frame, &ipc::try_send); }
std::int64_t ipc_recv(const Frame& frame) noexcept { return recv_with(frame, &ipc::recv); }
std::int64_t ipc_try_recv(const Frame& frame) noexcept { return recv_with(frame, &ipc::try_recv); }
std::int64_t ipc_reply(const Frame& frame) noexcept {
  auto saved = frame.cap_arg<0>();
  if (!saved) [[unlikely]] {
    return encode_error(saved.error());
  }

  ipc::Message message = frame.message();
  auto ctx = sender(message.tag);
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  return to_rax(saved->is_null() ? ipc::reply(**ctx, message)
                                 : ipc::reply_with(**ctx, *saved, message));
}

std::int64_t ipc_save_reply(const Frame&) noexcept {
  return to_rax(
      caller_context().and_then([](ipc::ThreadIpcContext* ctx) { return ipc::save_reply(*ctx); }));
}

std::int64_t ipc_signal(const Frame& frame) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  return to_rax(caller_context().and_then(
      [&](const ipc::ThreadIpcContext* ctx) { return ipc::signal(*ctx, *id); }));
}

std::int64_t ipc_wait(const Frame& frame) noexcept {
  auto id = frame.cap_arg<0>();
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  std::uint64_t timeout = frame.arg<1>();
  auto bits = caller_context().and_then([&](const ipc::ThreadIpcContext* ctx) {
    if (timeout == 0) {
      return ipc::wait(*ctx, *id);
    }

    return ipc::wait_for(*ctx, *id, nanoseconds(timeout));
  });

  if (!bits) [[unlikely]] {
    return encode_error(bits.error());
  }

  frame.set_second_result(*bits);
  return 0;
}

std::int64_t ipc_poll(const Frame& frame) noexcept { return wait_with(frame, &ipc::poll); }

std::int64_t ipc_set_buffer(const Frame& frame) noexcept {
  auto ctx = caller_context();
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  memory::VirtualAddress address = frame.address<0>();
  if (!address.is_null()) {
    if (!address.is_aligned(alignof(IpcBuffer))) [[unlikely]] {
      return encode_error(Error::InvalidAlignment);
    }

    if (!hw::user::is_user_range(address, sizeof(IpcBuffer))) [[unlikely]] {
      return encode_error(Error::InvalidArgument);
    }
  }

  // Not inside an IPC operation, being in this one.
  (*ctx)->set_user_buffer(address);
  return 0;
}
}  // namespace kernel::core::syscall::handlers

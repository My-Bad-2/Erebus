#pragma once

#include <cstdint>
#include <expected>
#include <time/chrono.hpp>

#include "core/cap.hpp"
#include "core/errors.hpp"
#include "core/ipc/endpoint.hpp"
#include "core/ipc/message.hpp"

namespace kernel::core::ipc {
[[nodiscard]] std::expected<void, Error> send(ThreadIpcContext& ctx, CapId endpoint,
                                              const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> try_send(ThreadIpcContext& ctx, CapId endpoint,
                                                  const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> call(ThreadIpcContext& ctx, CapId endpoint,
                                              const Message& request, Message& reply) noexcept;

[[nodiscard]] std::expected<void, Error> recv(ThreadIpcContext& ctx, CapId endpoint,
                                              Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> try_recv(ThreadIpcContext& ctx, CapId endpoint,
                                                  Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> reply(ThreadIpcContext& ctx,
                                               const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> reply_recv(ThreadIpcContext& ctx, CapId endpoint,
                                                    const Message& reply, Message& next) noexcept;

[[nodiscard]] std::expected<CapId, Error> save_reply(ThreadIpcContext& ctx) noexcept;

[[nodiscard]] std::expected<void, Error> reply_with(const ThreadIpcContext& ctx, CapId reply,
                                                    const Message& message) noexcept;

[[nodiscard]] std::expected<void, Error> signal(const ThreadIpcContext& ctx,
                                                CapId notification) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> wait(const ThreadIpcContext& ctx,
                                                       CapId notification) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> wait_for(const ThreadIpcContext& ctx,
                                                           CapId notification,
                                                           klib::Duration timeout) noexcept;

[[nodiscard]] std::expected<std::uint64_t, Error> poll(const ThreadIpcContext& ctx,
                                                       CapId notification) noexcept;
}  // namespace kernel::core::ipc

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
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
namespace {
template <typename T>
[[nodiscard]] std::expected<Held<T>, Error> find(const ThreadIpcContext& ctx, CapId id,
                                                 CapRights required) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return ctx.cspace()->acquire<T>(id, required);
}
}  // namespace

std::expected<void, Error> send(ThreadIpcContext& ctx, CapId endpoint,
                                const Message& message) noexcept {
  auto held = find<Endpoint>(ctx, endpoint, CapRights::Write);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->send(ctx, message, held->badge, held->rights);
}

std::expected<void, Error> try_send(ThreadIpcContext& ctx, CapId endpoint,
                                    const Message& message) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  utils::rcu::ReadGuard rcu;
  auto entry = ctx.cspace()->lookup(endpoint, rcu, CapRights::Write);
  if (!entry) [[unlikely]] {
    return std::unexpected(entry.error());
  }

  if (entry->type() != CapType::Endpoint) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return entry->as<Endpoint>()->try_send(ctx, message, entry->badge, entry->rights());
}

std::expected<void, Error> call(ThreadIpcContext& ctx, CapId endpoint, const Message& request,
                                Message& reply) noexcept {
  auto held = find<Endpoint>(ctx, endpoint, CapRights::Write);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->call(ctx, request, reply, held->badge, held->rights);
}

std::expected<void, Error> recv(ThreadIpcContext& ctx, CapId endpoint, Message& message) noexcept {
  auto held = find<Endpoint>(ctx, endpoint, CapRights::Read);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->recv(ctx, message, held->rights);
}

std::expected<void, Error> try_recv(ThreadIpcContext& ctx, CapId endpoint,
                                    Message& message) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  utils::rcu::ReadGuard rcu;
  auto entry = ctx.cspace()->lookup(endpoint, rcu, CapRights::Read);
  if (!entry) [[unlikely]] {
    return std::unexpected(entry.error());
  }

  if (entry->type() != CapType::Endpoint) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return entry->as<Endpoint>()->try_recv(ctx, message, entry->rights());
}

std::expected<void, Error> reply(ThreadIpcContext& ctx, const Message& message) noexcept {
  return Endpoint::reply(ctx, message);
}

std::expected<void, Error> reply_recv(ThreadIpcContext& ctx, CapId endpoint, const Message& reply,
                                      Message& next) noexcept {
  auto held = find<Endpoint>(ctx, endpoint, CapRights::Read);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->reply_recv(ctx, reply, next, held->rights);
}

std::expected<CapId, Error> save_reply(ThreadIpcContext& ctx) noexcept {
  return Endpoint::save_reply(ctx);
}

std::expected<void, Error> reply_with(const ThreadIpcContext& ctx, CapId reply,
                                      const Message& message) noexcept {
  return Endpoint::reply_with(ctx, reply, message);
}

std::expected<void, Error> signal(const ThreadIpcContext& ctx, CapId notification) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  utils::rcu::ReadGuard rcu;
  auto entry = ctx.cspace()->lookup(notification, rcu, CapRights::Write);
  if (!entry) [[unlikely]] {
    return std::unexpected(entry.error());
  }

  if (entry->type() != CapType::Notification) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  entry->as<Notification>()->signal(entry->badge != 0 ? entry->badge : 1);
  return {};
}

std::expected<std::uint64_t, Error> wait(const ThreadIpcContext& ctx, CapId notification) noexcept {
  auto held = find<Notification>(ctx, notification, CapRights::Read);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->wait();
}

std::expected<std::uint64_t, Error> wait_for(const ThreadIpcContext& ctx, CapId notification,
                                             klib::Duration timeout) noexcept {
  auto held = find<Notification>(ctx, notification, CapRights::Read);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  return held->object->wait_for(timeout);
}

std::expected<std::uint64_t, Error> poll(const ThreadIpcContext& ctx, CapId notification) noexcept {
  if (ctx.cspace() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  utils::rcu::ReadGuard rcu;
  auto entry = ctx.cspace()->lookup(notification, rcu, CapRights::Read);
  if (!entry) [[unlikely]] {
    return std::unexpected(entry.error());
  }

  if (entry->type() != CapType::Notification) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return entry->as<Notification>()->poll();
}
}  // namespace kernel::core::ipc

#pragma once

#include <cstddef>
#include <string_view>
#include <vector.hpp>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
class ServiceRegistry {
  static constexpr std::size_t MAX_ENTRIES = 256;
  static constexpr std::size_t MAX_WAITERS = 256;

  struct Entry {
    rt::registry::NamePayload name{};
    sys::CapId endpoint{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
  };

  struct Waiter {
    rt::registry::NamePayload name{};
    sys::CapId reply_cap{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
  };

  sys::CapId m_endpoint;
  ulib::Vector<Entry> m_entries{};
  ulib::Vector<Waiter> m_waiters{};

  [[nodiscard]] sys::CapId find_endpoint(std::string_view name) const noexcept {
    for (const Entry& e : m_entries.view()) {
      if (e.name.view() == name) {
        return e.endpoint;
      }
    }

    return sys::NULL_CAP;
  }

  void wake_waiters(std::string_view name, sys::CapId service_ep) noexcept {
    std::size_t i = 0;
    while (i < m_waiters.size()) {
      if (m_waiters[i].name.view() != name) {
        ++i;
        continue;
      }

      const sys::CapId reply_cap = m_waiters[i].reply_cap;
      m_waiters.swap_erase(m_waiters.begin() + i);

      // Reuses this thread's IpcBuffer for deferred replies; caller must not read `req` after.
      auto reply =
          rt::rpc::Reply::ok_cap(service_ep, sys::CapRights::ClientCall | sys::CapRights::Grant);
      if (const auto staged = reply.stage()) {
        (void)sys::ipc::reply(*staged, reply_cap);
      }

      (void)sys::cap::remove(sys::NULL_CAP, reply_cap);
    }
  }

  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept {
    using rt::registry::NamePayload;
    using rt::registry::Op;
    using rt::registry::OwnerPayload;

    if (static_cast<Op>(req.label()) == Op::UnregisterOwner) {
      req.release_caps(0);
      if (req.badge() != 0) {
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      auto owner = req.read<OwnerPayload>();
      if (!owner || owner->owner_badge == 0) {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      std::size_t i = 0;
      while (i < m_entries.size()) {
        if (m_entries[i].owner_badge != owner->owner_badge) {
          ++i;
          continue;
        }

        sys::debug::print("registry: cleaned up '{}' (owner #{})\n", m_entries[i].name.view(),
                          owner->owner_badge);
        (void)sys::cap::remove(sys::NULL_CAP, m_entries[i].endpoint);
        m_entries.swap_erase(m_entries.begin() + i);
      }

      i = 0;
      while (i < m_waiters.size()) {
        if (m_waiters[i].owner_badge != owner->owner_badge) {
          ++i;
          continue;
        }

        (void)sys::cap::remove(sys::NULL_CAP, m_waiters[i].reply_cap);
        m_waiters.swap_erase(m_waiters.begin() + i);
      }

      return rt::rpc::Reply::ok();
    }

    const auto payload = req.read<NamePayload>();
    if (!payload || payload->view().empty()) {
      req.release_caps(0);
      return rt::rpc::Reply::error(sys::Error::InvalidArgument);
    }

    const std::string_view name = payload->view();
    switch (static_cast<Op>(req.label())) {
      case Op::Register: {
        const sys::CapId ep = req.cap(0);
        req.release_caps(1);
        if (ep.is_null()) {
          return rt::rpc::Reply::error(sys::Error::InvalidArgument);
        }

        if (!find_endpoint(name).is_null()) {
          (void)sys::cap::remove(sys::NULL_CAP, ep);
          return rt::rpc::Reply::error(sys::Error::InvalidState);
        }

        const Entry entry{
            .name = *payload,
            .endpoint = ep,
            .owner_badge = req.badge(),
        };

        if (m_entries.size() >= MAX_ENTRIES || !m_entries.push_back(entry)) {
          (void)sys::cap::remove(sys::NULL_CAP, ep);
          return rt::rpc::Reply::error(sys::Error::OutOfMemory);
        }

        sys::debug::print("registry: published '{}'\n", name);
        wake_waiters(name, ep);
        return rt::rpc::Reply::ok();
      }

      case Op::Lookup: {
        req.release_caps(0);
        const sys::CapId ep = find_endpoint(name);
        if (ep.is_null()) {
          return rt::rpc::Reply::error(sys::Error::NotFound);
        }

        return rt::rpc::Reply::ok_cap(ep, sys::CapRights::ClientCall | sys::CapRights::Grant);
      }

      case Op::WaitLookup: {
        req.release_caps(0);
        if (!req.reply_required()) {
          return rt::rpc::Reply::none();
        }

        const sys::CapId ep = find_endpoint(name);
        if (!ep.is_null()) {
          return rt::rpc::Reply::ok_cap(ep, sys::CapRights::ClientCall | sys::CapRights::Grant);
        }

        // Reserve before consuming the implicit reply capability so OOM cannot orphan the caller.
        if (m_waiters.size() >= MAX_WAITERS || !m_waiters.reserve(m_waiters.size() + 1)) {
          return rt::rpc::Reply::error(sys::Error::OutOfMemory);
        }

        const auto saved = sys::ipc::save_reply();
        if (!saved) {
          return rt::rpc::Reply::error(saved.error());
        }

        (void)m_waiters.push_back(
            Waiter{.name = *payload, .reply_cap = *saved, .owner_badge = req.badge()});
        return rt::rpc::Reply::defer();
      }

      case Op::Unregister: {
        req.release_caps(0);
        for (std::size_t i = 0; i < m_entries.size(); ++i) {
          if (m_entries[i].name.view() == name) {
            const std::uint64_t owner = m_entries[i].owner_badge;
            if (owner != req.badge()) {
              return rt::rpc::Reply::error(sys::Error::AccessDenied);
            }

            (void)sys::cap::remove(sys::NULL_CAP, m_entries[i].endpoint);
            m_entries.swap_erase(m_entries.begin() + i);
            sys::debug::print("registry: unpublished '{}'\n", name);
            return rt::rpc::Reply::ok();
          }
        }

        return rt::rpc::Reply::error(sys::Error::NotFound);
      }
      default:
        break;
    }

    req.release_caps(0);
    return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }

 public:
  explicit ServiceRegistry(const sys::CapId endpoint) noexcept : m_endpoint(endpoint) {}
  ServiceRegistry(const ServiceRegistry&) = delete;
  ServiceRegistry& operator=(const ServiceRegistry&) = delete;
  ServiceRegistry(ServiceRegistry&&) = delete;
  ServiceRegistry& operator=(ServiceRegistry&&) = delete;

  ~ServiceRegistry() noexcept {
    for (const Waiter& w : m_waiters.view()) {
      if (const auto staged = rt::rpc::Reply::error(sys::Error::InvalidState).stage()) {
        (void)sys::ipc::reply(*staged, w.reply_cap);
      }

      (void)sys::cap::remove(sys::NULL_CAP, w.reply_cap);
    }

    for (const Entry& e : m_entries.view()) {
      (void)sys::cap::remove(sys::NULL_CAP, e.endpoint);
    }
  }

  void run() noexcept {
    rt::rpc::Server server{m_endpoint};
    (void)server.run([this](const rt::rpc::Request& req) { return handle(req); });
  }
};
}  // namespace user::root

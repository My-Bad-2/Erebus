#pragma once

#include <string.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <utility>

#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::rt::registry {
inline constexpr std::size_t MAX_SERVICE_NAME = 32;

enum class Op : std::uint32_t {
  Register = 1,         // req: NamePayload + 1 Endpoint cap -> ok()
  Lookup = 2,           // req: NamePayload -> ok_cap(endpoint) or NotFound
  WaitLookup = 3,       // req: NamePayload -> ok_cap(endpoint) (defers until registered)
  Unregister = 4,       // req: NamePayload -> ok() or NotFound
  UnregisterOwner = 5,  // req: OwnerPayload -> ok() (unbadged supervisor only)
};

struct OwnerPayload {
  std::uint64_t owner_badge{0};
};
static_assert(rpc::Payload<OwnerPayload>);

struct NamePayload {
  char name[MAX_SERVICE_NAME]{};

  [[nodiscard]] static sys::Result<NamePayload> make(const std::string_view sv) noexcept {
    if (sv.empty() || sv.size() >= MAX_SERVICE_NAME || sv.find('\0') != std::string_view::npos)
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    NamePayload out{};
    ulib::memcpy(out.name, sv.data(), sv.size());
    out.name[sv.size()] = '\0';
    return out;
  }

  [[nodiscard]] std::string_view view() const noexcept {
    std::size_t len = 0;
    while (len < MAX_SERVICE_NAME && name[len] != '\0') {
      ++len;
    }

    return {name, len};
  }
};
static_assert(rpc::Payload<NamePayload>);

[[nodiscard]] inline sys::CapId default_endpoint() noexcept {
  const StartupInfo* si = startup_info();
  return si != nullptr ? si->registry_cap() : sys::NULL_CAP;
}

[[nodiscard]] inline sys::Result<void> publish(
    std::string_view name, sys::CapId service_endpoint,
    sys::CapRights client_rights = sys::CapRights::ClientCall | sys::CapRights::Grant,
    sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (service_endpoint.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto payload = NamePayload::make(name);
  if (!payload) [[unlikely]] {
    return std::unexpected(payload.error());
  }

  const sys::CapTransfer cap{.src_cap = service_endpoint, .rights_mask = client_rights};
  return rpc::call_void(registry_ep, std::to_underlying(Op::Register), *payload,
                        std::span{&cap, 1});
}

[[nodiscard]] inline sys::Result<sys::CapId> lookup(
    std::string_view name, sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  const auto payload = NamePayload::make(name);
  if (!payload) [[unlikely]] {
    return std::unexpected(payload.error());
  }

  return rpc::call_raw(registry_ep, std::to_underlying(Op::Lookup), *payload)
      .and_then([](const rpc::Reader& r) -> sys::Result<sys::CapId> {
        const sys::CapId cap = r.cap(0);
        if (cap.is_null()) [[unlikely]] {
          r.release_caps(0);
          return std::unexpected(sys::Error::NotFound);
        }

        r.release_caps(1);
        return cap;
      });
}

[[nodiscard]] inline sys::Result<sys::CapId> wait_for(
    std::string_view name, sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  const auto payload = NamePayload::make(name);
  if (!payload) [[unlikely]] {
    return std::unexpected(payload.error());
  }

  return rpc::call_raw(registry_ep, std::to_underlying(Op::WaitLookup), *payload)
      .and_then([](const rpc::Reader& r) -> sys::Result<sys::CapId> {
        const sys::CapId cap = r.cap(0);
        if (cap.is_null()) [[unlikely]] {
          r.release_caps(0);
          return std::unexpected(sys::Error::NotFound);
        }

        r.release_caps(1);
        return cap;
      });
}

[[nodiscard]] inline sys::Result<void> unpublish(
    std::string_view name, sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  auto payload = NamePayload::make(name);
  if (!payload) [[unlikely]] {
    return std::unexpected(payload.error());
  }

  return rpc::call_void(registry_ep, std::to_underlying(Op::Unregister), *payload);
}

[[nodiscard]] inline sys::Result<void> unpublish_owner(std::uint64_t owner_badge,
                                                       sys::CapId registry_ep) noexcept {
  if (registry_ep.is_null() || owner_badge == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return rpc::call_void(registry_ep, std::to_underlying(Op::UnregisterOwner),
                        OwnerPayload{.owner_badge = owner_badge});
}
}  // namespace user::rt::registry
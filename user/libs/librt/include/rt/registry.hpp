#pragma once

#include <string.h>

#include <array>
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
#include "sys/syscalls.hpp"

namespace user::rt::registry {
inline constexpr std::size_t MAX_SERVICE_NAME = 32;
inline constexpr std::size_t MAX_LIST_ENTRIES = 8;
inline constexpr std::size_t MAX_TRACKER_BATCH = sys::MsgTag::MAX_EXTRA_CAPS;
inline constexpr std::uint64_t ANON_CLIENT_BADGE = 1;

using ProtocolId = std::uint64_t;
inline constexpr ProtocolId PROTOCOL_NONE = 0;

[[nodiscard]] consteval ProtocolId protocol_id(const std::string_view name) noexcept {
  // FNV-1a 64-bit hash; remap 0 -> 1 so valid protocol IDs never collide with PROTOCOL_NONE.
  std::uint64_t hash = 14695981039346656037ull;
  for (const char c : name) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash != PROTOCOL_NONE ? hash : 1;
}

enum class ServiceFlags : std::uint32_t {
  None = 0,
  PerClientBadge = 1u << 0,
  TrackOwner = 1u << 1,
};

[[nodiscard]] constexpr ServiceFlags operator|(ServiceFlags a, ServiceFlags b) noexcept {
  return static_cast<ServiceFlags>(std::to_underlying(a) | std::to_underlying(b));
}

[[nodiscard]] constexpr ServiceFlags operator&(ServiceFlags a, ServiceFlags b) noexcept {
  return static_cast<ServiceFlags>(std::to_underlying(a) & std::to_underlying(b));
}

[[nodiscard]] constexpr ServiceFlags operator~(ServiceFlags a) noexcept {
  return static_cast<ServiceFlags>(~std::to_underlying(a));
}

[[nodiscard]] constexpr bool has_flag(ServiceFlags flags, ServiceFlags bit) noexcept {
  return (std::to_underlying(flags) & std::to_underlying(bit)) != 0;
}

enum class Op : std::uint32_t {
  Register = 1,              // req: NamePayload + 1 Endpoint cap -> ok()
  Lookup = 2,                // req: NamePayload -> ok_cap(endpoint) or NotFound
  WaitLookup = 3,            // req: NamePayload -> ok_cap(endpoint) (defers until registered)
  Unregister = 4,            // req: NamePayload -> ok() or NotFound
  UnregisterOwner = 5,       // req: OwnerPayload -> ok() (unbadged supervisor only)
  RegisterService = 6,       // req: RegisterServiceReq + 1 Endpoint cap -> ok()
  LookupByProtocol = 7,      // req: ProtocolReq -> ServiceDesc + 1 Endpoint cap
  WaitLookupByProtocol = 8,  // req: ProtocolReq -> ServiceDesc + 1 Endpoint cap (deferred)
  ListServices = 9,          // req: ListReq -> ListReply
  QueryTrackers = 10,        // req: ListReq -> TrackerListReply + N caps (supervisor only)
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

struct RegisterServiceReq {
  NamePayload name{};
  ProtocolId protocol_id{PROTOCOL_NONE};
  std::uint32_t version{1};
  ServiceFlags flags{ServiceFlags::None};
  sys::CapRights client_rights{sys::CapRights::ClientCall};
  std::uint8_t pad[3]{};
  std::uint32_t release_owner_op{0};
};
static_assert(rpc::Payload<RegisterServiceReq>);

struct ProtocolReq {
  ProtocolId protocol_id{PROTOCOL_NONE};
  std::uint32_t min_version{0};
  std::uint32_t instance_index{0};
};
static_assert(rpc::Payload<ProtocolReq>);

struct ServiceDesc {
  NamePayload name{};
  ProtocolId protocol_id{PROTOCOL_NONE};
  std::uint32_t version{1};
  ServiceFlags flags{ServiceFlags::None};
  std::uint64_t owner_badge{0};
};
static_assert(rpc::Payload<ServiceDesc>);

struct ListReq {
  std::uint32_t start_index{0};
  std::uint32_t reserved{0};
  ProtocolId filter_protocol_id{PROTOCOL_NONE};
};
static_assert(rpc::Payload<ListReq>);

struct ListReply {
  std::uint32_t total{0};
  std::uint32_t count{0};
  std::array<ServiceDesc, MAX_LIST_ENTRIES> entries{};
};
static_assert(rpc::Payload<ListReply>);

struct TrackerEntry {
  std::uint64_t owner_badge{0};
  std::uint32_t release_owner_op{0};
  std::uint32_t reserved{0};
};
static_assert(rpc::Payload<TrackerEntry>);

struct TrackerListReply {
  std::uint32_t total{0};
  std::uint32_t count{0};
  std::array<TrackerEntry, MAX_TRACKER_BATCH> entries{};
};
static_assert(rpc::Payload<TrackerListReply>);

struct ResolvedService {
  sys::CapId endpoint{sys::NULL_CAP};
  ServiceDesc desc{};
};

struct TrackerBatch {
  std::uint32_t total{0};
  std::uint32_t count{0};
  std::array<TrackerEntry, MAX_TRACKER_BATCH> entries{};
  std::array<sys::CapId, MAX_TRACKER_BATCH> endpoints{};

  void close_all() noexcept {
    for (std::uint32_t i = 0; i < count && i < MAX_TRACKER_BATCH; ++i) {
      if (!endpoints[i].is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, endpoints[i]);
        endpoints[i] = sys::NULL_CAP;
      }
    }
    count = 0;
  }
};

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

[[nodiscard]] inline sys::Result<void> publish_service(
    std::string_view name, ProtocolId protocol_id, sys::CapId service_endpoint,
    sys::CapRights client_rights = sys::CapRights::ClientCall | sys::CapRights::Grant,
    ServiceFlags flags = ServiceFlags::PerClientBadge, std::uint32_t release_owner_op = 0,
    std::uint32_t version = 1, sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (service_endpoint.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  constexpr auto ALLOWED_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;
  if (client_rights == sys::CapRights::None ||
      (client_rights & ~ALLOWED_RIGHTS) != sys::CapRights::None) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (has_flag(flags, ServiceFlags::TrackOwner) && release_owner_op == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto payload = NamePayload::make(name);
  if (!payload) [[unlikely]] {
    return std::unexpected(payload.error());
  }

  sys::CapRights transfer_rights = client_rights;
  if (has_flag(flags, ServiceFlags::PerClientBadge)) {
    transfer_rights = transfer_rights | sys::CapRights::Mint;
  }
  if (has_flag(flags, ServiceFlags::TrackOwner)) {
    transfer_rights = transfer_rights | sys::CapRights::ClientCall;
  }

  const RegisterServiceReq req{
      .name = *payload,
      .protocol_id = protocol_id,
      .version = version,
      .flags = flags,
      .client_rights = client_rights,
      .release_owner_op = release_owner_op,
  };
  const sys::CapTransfer cap{.src_cap = service_endpoint, .rights_mask = transfer_rights};
  return rpc::call_void(registry_ep, std::to_underlying(Op::RegisterService), req,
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

[[nodiscard]] inline sys::Result<ResolvedService> lookup_protocol(
    ProtocolId protocol_id, std::uint32_t min_version = 0, std::uint32_t instance_index = 0,
    sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (protocol_id == PROTOCOL_NONE) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const ProtocolReq req{
      .protocol_id = protocol_id,
      .min_version = min_version,
      .instance_index = instance_index,
  };
  return rpc::call_raw(registry_ep, std::to_underlying(Op::LookupByProtocol), req)
      .and_then([](const rpc::Reader& r) -> sys::Result<ResolvedService> {
        const auto desc = r.read<ServiceDesc>();
        const sys::CapId ep = r.cap(0);
        r.release_caps(ep.is_null() ? 0 : 1);
        if (!desc || ep.is_null()) [[unlikely]] {
          if (!ep.is_null()) {
            (void)sys::cap::remove(sys::NULL_CAP, ep);
          }

          return std::unexpected(desc ? sys::Error::InvalidState : desc.error());
        }

        return ResolvedService{.endpoint = ep, .desc = *desc};
      });
}

[[nodiscard]] inline sys::Result<ResolvedService> wait_for_protocol(
    ProtocolId protocol_id, std::uint32_t min_version = 0, std::uint32_t instance_index = 0,
    sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (protocol_id == PROTOCOL_NONE) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const ProtocolReq req{
      .protocol_id = protocol_id,
      .min_version = min_version,
      .instance_index = instance_index,
  };
  return rpc::call_raw(registry_ep, std::to_underlying(Op::WaitLookupByProtocol), req)
      .and_then([](const rpc::Reader& r) -> sys::Result<ResolvedService> {
        const auto desc = r.read<ServiceDesc>();
        const sys::CapId ep = r.cap(0);
        r.release_caps(ep.is_null() ? 0 : 1);
        if (!desc || ep.is_null()) [[unlikely]] {
          if (!ep.is_null()) {
            (void)sys::cap::remove(sys::NULL_CAP, ep);
          }

          return std::unexpected(desc ? sys::Error::InvalidState : desc.error());
        }

        return ResolvedService{.endpoint = ep, .desc = *desc};
      });
}

[[nodiscard]] inline sys::Result<ListReply> list_services(
    std::uint32_t start_index = 0, ProtocolId filter_protocol_id = PROTOCOL_NONE,
    sys::CapId registry_ep = default_endpoint()) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  return rpc::call<ListReply>(
      registry_ep, std::to_underlying(Op::ListServices),
      ListReq{.start_index = start_index, .filter_protocol_id = filter_protocol_id});
}

[[nodiscard]] inline sys::Result<TrackerBatch> query_trackers(std::uint32_t start_index,
                                                              sys::CapId registry_ep) noexcept {
  if (registry_ep.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return rpc::call_raw(registry_ep, std::to_underlying(Op::QueryTrackers),
                       ListReq{.start_index = start_index})
      .and_then([](const rpc::Reader& r) -> sys::Result<TrackerBatch> {
        const auto body = r.read<TrackerListReply>();
        if (!body || body->count > MAX_TRACKER_BATCH || r.cap_count() < body->count) [[unlikely]] {
          r.release_caps(0);
          return std::unexpected(body ? sys::Error::InvalidState : body.error());
        }

        TrackerBatch batch{
            .total = body->total,
            .count = body->count,
            .entries = body->entries,
        };
        for (std::uint32_t i = 0; i < body->count; ++i) {
          batch.endpoints[i] = r.cap(i);
        }

        r.release_caps(static_cast<std::uint8_t>(body->count));
        return batch;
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

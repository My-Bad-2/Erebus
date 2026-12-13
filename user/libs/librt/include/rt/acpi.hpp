#pragma once

#include <string.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <utility>
#include <vector.hpp>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::rt::acpi {
inline constexpr std::string_view SERVICE_NAME = "acpi";
inline constexpr registry::ProtocolId PROTOCOL_ID = registry::protocol_id("erebus.acpi.v1");
inline constexpr std::size_t MAX_PATH_LEN = 64;
inline constexpr std::size_t MAX_ID_LEN = 16;
inline constexpr std::size_t MAX_RESOURCES_PER_REPLY = 8;
inline constexpr std::size_t MAX_TABLE_CHUNK_BYTES = 256;

// Fixed-event notification bitmask delivered to subscribed Notification caps.
inline constexpr std::uint64_t EVENT_POWER_BUTTON = 1ul << 0;
inline constexpr std::uint64_t EVENT_SLEEP_BUTTON = 1ul << 1;

enum class Op : std::uint32_t {
  GetInfo = 1,             // req: empty -> AcpiInfo
  RoutePciIrq = 2,         // req: RouteIrqReq -> RouteIrqReply
  ListDevices = 3,         // req: ListDevicesReq -> DeviceInfo
  FindDeviceByHid = 4,     // req: FindByHidReq -> DeviceInfo
  GetDeviceResources = 5,  // req: ResourceReq -> ResourceReply
  EvalInteger = 6,         // req: PathReq -> IntegerReply
  SetPowerState = 7,       // req: PowerReq -> ok()
  SubscribeEvents = 8,     // req: SubscribeReq + 1 Notification cap -> ok()
  UnsubscribeEvents = 9,   // req: SubscribeReq -> ok()
  GetTable = 10,           // req: GetTableReq -> GetTableReply
};

enum class PowerAction : std::uint32_t {
  Shutdown = 1,  // ACPI S5 soft-off
  Reboot = 2,    // FADT reset register / uacpi_reboot()
  SleepS3 = 3,   // ACPI S3 suspend-to-RAM
};

enum class ResourceKind : std::uint8_t {
  None = 0,
  Mmio = 1,
  IoPort = 2,
  Irq = 3,
};

struct AcpiInfo {
  std::uint8_t fadt_revision{0};
  std::uint8_t hardware_reduced{0};
  std::uint8_t has_pm_timer{0};
  std::uint8_t reserved{0};
  std::uint32_t sci_gsi{0};
  char oem_id[8]{};         // 6-byte OEM ID + NUL
  char oem_table_id[16]{};  // 8-byte OEM Table ID + NUL
};
static_assert(rpc::Payload<AcpiInfo>);

struct RouteIrqReq {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};
  std::uint8_t pin{0};  // 0 = INTA#, 1 = INTB#, 2 = INTC#, 3 = INTD#
  std::uint8_t pad[3]{};
};
static_assert(rpc::Payload<RouteIrqReq>);

struct RouteIrqReply {
  std::uint32_t gsi{0};
  std::uint8_t level_triggered{0};  // 1 = level, 0 = edge
  std::uint8_t active_low{0};       // 1 = active-low, 0 = active-high
  std::uint8_t shared{0};
  std::uint8_t pad{0};

  [[nodiscard]] constexpr sys::GsiFlags gsi_flags() const noexcept {
    sys::GsiFlags f = sys::GsiFlags::EdgeActiveHigh;
    if (level_triggered != 0) f = f | sys::GsiFlags::Level;
    if (active_low != 0) f = f | sys::GsiFlags::ActiveLow;
    return f;
  }
};
static_assert(rpc::Payload<RouteIrqReply>);

struct ListDevicesReq {
  std::uint32_t index{0};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<ListDevicesReq>);

struct FindByHidReq {
  char hid[MAX_ID_LEN]{};
  std::uint32_t index{0};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<FindByHidReq>);

struct DeviceInfo {
  char path[MAX_PATH_LEN]{};
  char hid[MAX_ID_LEN]{};
  char uid[MAX_ID_LEN]{};
  std::uint64_t adr{0};
  std::uint32_t sta{0};  // _STA bitmask (present=0x1, enabled=0x2, functional=0x8)
  std::uint8_t has_hid{0};
  std::uint8_t has_uid{0};
  std::uint8_t has_adr{0};
  std::uint8_t pad{0};

  [[nodiscard]] std::string_view path_view() const noexcept {
    return {path, ulib::strnlen(path, MAX_PATH_LEN)};
  }

  [[nodiscard]] std::string_view hid_view() const noexcept {
    return {hid, ulib::strnlen(hid, MAX_ID_LEN)};
  }
};
static_assert(rpc::Payload<DeviceInfo>);

struct PathReq {
  char path[MAX_PATH_LEN]{};

  [[nodiscard]] static sys::Result<PathReq> make(std::string_view sv) noexcept {
    if (sv.empty() || sv.size() >= MAX_PATH_LEN || sv.find('\0') != std::string_view::npos)
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    PathReq out{};
    ulib::memcpy(out.path, sv.data(), sv.size());
    out.path[sv.size()] = '\0';
    return out;
  }

  [[nodiscard]] std::string_view view() const noexcept {
    return {path, ulib::strnlen(path, MAX_PATH_LEN)};
  }
};
static_assert(rpc::Payload<PathReq>);

struct ResourceReq {
  char path[MAX_PATH_LEN]{};
  std::uint32_t start_index{0};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<ResourceReq>);

struct Resource {
  ResourceKind kind{ResourceKind::None};
  // For Irq: bit0=level, bit1=active_low, bit2=shared; for Mmio: bit0=writable
  std::uint8_t flags{0};
  std::uint16_t pad[3]{};
  std::uint64_t base{0};    // Physical address, I/O port base, or GSI number
  std::uint64_t length{0};  // Byte/port length, or 1 for Irq
};
static_assert(sizeof(Resource) == 24);

struct ResourceReply {
  std::uint32_t count{0};  // Valid entries in `items`
  std::uint32_t total{0};  // Total resources on device (for pagination)
  std::array<Resource, MAX_RESOURCES_PER_REPLY> items{};
};
static_assert(rpc::Payload<ResourceReply>);

struct IntegerReply {
  std::uint64_t value{0};
};
static_assert(rpc::Payload<IntegerReply>);

struct PowerReq {
  PowerAction action{PowerAction::Shutdown};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<PowerReq>);

struct SubscribeReq {
  std::uint64_t event_mask{EVENT_POWER_BUTTON | EVENT_SLEEP_BUTTON};
};
static_assert(rpc::Payload<SubscribeReq>);

struct GetTableReq {
  char signature[4]{};
  std::uint32_t instance{0};
  std::uint32_t offset{0};
  std::uint32_t pad{0};

  [[nodiscard]] static sys::Result<GetTableReq> make(std::string_view sig, std::uint32_t offset = 0,
                                                     std::uint32_t instance = 0) noexcept {
    if (sig.size() != 4) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    GetTableReq req{.instance = instance, .offset = offset};
    ulib::memcpy(req.signature, sig.data(), 4);
    return req;
  }
};
static_assert(rpc::Payload<GetTableReq>);

struct GetTableReply {
  std::uint32_t total_length{0};
  std::uint32_t chunk_length{0};
  std::array<std::byte, MAX_TABLE_CHUNK_BYTES> data{};
};
static_assert(rpc::Payload<GetTableReply>);

class Client {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr explicit Client(sys::CapId endpoint = sys::NULL_CAP) noexcept : m_ep(endpoint) {}

  [[nodiscard]] static sys::Result<Client> connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    return registry::lookup(SERVICE_NAME, registry_ep).transform([](sys::CapId ep) {
      return Client{ep};
    });
  }

  [[nodiscard]] static sys::Result<Client> wait_connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    return registry::wait_for(SERVICE_NAME, registry_ep).transform([](sys::CapId ep) {
      return Client{ep};
    });
  }

  [[nodiscard]] constexpr sys::CapId endpoint() const noexcept { return m_ep; }

  [[nodiscard]] sys::Result<AcpiInfo> get_info() const noexcept {
    return rpc::call<AcpiInfo>(m_ep, std::to_underlying(Op::GetInfo));
  }

  [[nodiscard]] sys::Result<RouteIrqReply> route_pci_irq(std::uint16_t segment, std::uint8_t bus,
                                                         std::uint8_t device,
                                                         std::uint8_t pin) const noexcept {
    const RouteIrqReq req{
        .segment = segment,
        .bus = bus,
        .device = device,
        .pin = pin,
    };
    return rpc::call<RouteIrqReply>(m_ep, std::to_underlying(Op::RoutePciIrq), req);
  }

  [[nodiscard]] sys::Result<DeviceInfo> list_device(std::uint32_t index) const noexcept {
    const ListDevicesReq req{.index = index};
    return rpc::call<DeviceInfo>(m_ep, std::to_underlying(Op::ListDevices), req);
  }

  [[nodiscard]] sys::Result<DeviceInfo> find_device_by_hid(std::string_view hid,
                                                           std::uint32_t index = 0) const noexcept {
    if (hid.empty() || hid.size() >= MAX_ID_LEN || hid.find('\0') != std::string_view::npos) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    FindByHidReq req{.index = index};
    ulib::memcpy(req.hid, hid.data(), hid.size());
    req.hid[hid.size()] = '\0';
    return rpc::call<DeviceInfo>(m_ep, std::to_underlying(Op::FindDeviceByHid), req);
  }

  [[nodiscard]] sys::Result<ResourceReply> get_resources(
      std::string_view path, std::uint32_t start_index = 0) const noexcept {
    if (path.empty() || path.size() >= MAX_PATH_LEN || path.find('\0') != std::string_view::npos) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    ResourceReq req{.start_index = start_index};
    ulib::memcpy(req.path, path.data(), path.size());
    req.path[path.size()] = '\0';
    return rpc::call<ResourceReply>(m_ep, std::to_underlying(Op::GetDeviceResources), req);
  }

  [[nodiscard]] sys::Result<std::uint64_t> eval_integer(std::string_view path) const noexcept {
    auto req = PathReq::make(path);
    if (!req) {
      return std::unexpected(req.error());
    }

    return rpc::call<IntegerReply>(m_ep, std::to_underlying(Op::EvalInteger), *req)
        .transform([](const IntegerReply& r) { return r.value; });
  }

  [[nodiscard]] sys::Result<void> set_power_state(PowerAction action) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::SetPowerState), PowerReq{.action = action});
  }

  [[nodiscard]] sys::Result<void> subscribe_events(
      sys::CapId notification,
      std::uint64_t mask = EVENT_POWER_BUTTON | EVENT_SLEEP_BUTTON) const noexcept {
    const sys::CapTransfer cap{
        .src_cap = notification,
        .rights_mask = sys::CapRights::Write | sys::CapRights::Mint,
    };

    const SubscribeReq req{.event_mask = mask};
    return rpc::call_void(m_ep, std::to_underlying(Op::SubscribeEvents), req, std::span{&cap, 1});
  }

  [[nodiscard]] sys::Result<void> unsubscribe_events(
      std::uint64_t mask = EVENT_POWER_BUTTON | EVENT_SLEEP_BUTTON) const noexcept {
    const SubscribeReq req{.event_mask = mask};
    return rpc::call_void(m_ep, std::to_underlying(Op::UnsubscribeEvents), req);
  }

  [[nodiscard]] sys::Result<GetTableReply> get_table_chunk(
      std::string_view signature, std::uint32_t offset = 0,
      std::uint32_t instance = 0) const noexcept {
    const auto req = GetTableReq::make(signature, offset, instance);
    if (!req) {
      return std::unexpected(req.error());
    }

    return rpc::call<GetTableReply>(m_ep, std::to_underlying(Op::GetTable), *req);
  }

  [[nodiscard]] sys::Result<ulib::Vector<std::byte>> read_table(
      std::string_view signature, std::uint32_t instance = 0) const noexcept {
    auto first = get_table_chunk(signature, 0, instance);
    if (!first) {
      return std::unexpected(first.error());
    }

    ulib::Vector<std::byte> out;
    if (!out.resize(first->total_length)) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    std::size_t copied = std::min<std::size_t>(first->chunk_length, first->total_length);
    if (copied > 0) {
      ulib::memcpy(out.data(), first->data.data(), copied);
    }

    while (copied < first->total_length) {
      auto next = get_table_chunk(signature, static_cast<std::uint32_t>(copied), instance);
      if (!next) {
        return std::unexpected(next.error());
      }
      if (next->chunk_length == 0) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidState);
      }

      const std::size_t n = std::min<std::size_t>(next->chunk_length, first->total_length - copied);
      ulib::memcpy(out.data() + copied, next->data.data(), n);
      copied += n;
    }

    return out;
  }
};
}  // namespace user::rt::acpi